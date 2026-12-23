#include "graphicspage.hpp"

#include "sdlinit.hpp"

#include <QComboBox>
#include <QCoreApplication>
#include <QFile>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QStandardItemModel>
#include <components/config/launchersettings.hpp>

#include <components/misc/display.hpp>
#include <components/settings/values.hpp>

#include <QMessageBox>
#include <QScreen>

#include <SDL_video.h>

#include <array>

Launcher::GraphicsPage::GraphicsPage(
    Config::LauncherSettings& launcherSettings, const QString& logPath, QWidget* parent)
    : QWidget(parent)
    , mLauncherSettings(launcherSettings)
    , mLogPath(logPath)
{
    setObjectName("GraphicsPage");
    setupUi(this);

    auto* gpuBox = new QGroupBox(tr("Rendering GPU"), this);
    auto* gpuLayout = new QFormLayout(gpuBox);
    mRendererSelector = new QComboBox(gpuBox);
    mRendererSelector->addItem(tr("OpenGL"), "opengl");
    mRendererSelector->addItem(tr("Vulkan (experimental)"), "vulkan");
#ifdef Q_OS_WIN
    const auto vulkanModule = QStringLiteral("/openmw-renderer-vulkan.dll");
#else
    const auto vulkanModule = QStringLiteral("/openmw-renderer-vulkan.so");
#endif
    if (!QFile::exists(QCoreApplication::applicationDirPath() + vulkanModule))
    {
        auto* model = static_cast<QStandardItemModel*>(mRendererSelector->model());
        model->item(1)->setEnabled(false);
        model->item(1)->setToolTip(tr("The Vulkan renderer module is not installed with this build."));
    }
    mRendererSelector->setToolTip(
        tr("Applies the next time you launch the game."));
    gpuLayout->addRow(tr("Renderer"), mRendererSelector);
    mGpuSelector = new QComboBox(gpuBox);
    mGpuSelector->setToolTip(tr("Applies the next time you launch the game."));
    mLastRenderer = new QLabel(gpuBox);
    mLastRenderer->setTextFormat(Qt::PlainText);
    mLastRenderer->setWordWrap(true);
    mLastRenderer->setTextInteractionFlags(Qt::TextSelectableByMouse);
    gpuLayout->addRow(tr("GPU"), mGpuSelector);
    gpuLayout->addRow(tr("Last game renderer"), mLastRenderer);
    verticalLayout->insertWidget(0, gpuBox);

    // Set the maximum res we can set in windowed mode
    QRect res = getMaximumResolution();
    customWidthSpinBox->setMaximum(res.width());
    customHeightSpinBox->setMaximum(res.height());

    connect(windowModeComboBox, qOverload<int>(&QComboBox::currentIndexChanged), this,
        &GraphicsPage::slotFullScreenChanged);
    connect(standardRadioButton, &QRadioButton::toggled, this, &GraphicsPage::slotStandardToggled);
    connect(screenComboBox, qOverload<int>(&QComboBox::currentIndexChanged), this, &GraphicsPage::screenChanged);
    connect(framerateLimitCheckBox, &QCheckBox::toggled, this, &GraphicsPage::slotFramerateLimitToggled);
}

bool Launcher::GraphicsPage::setupSDL()
{
    bool sdlConnectSuccessful = initSDL();
    if (!sdlConnectSuccessful)
    {
        return false;
    }

    int displays = SDL_GetNumVideoDisplays();

    if (displays < 0)
    {
        QMessageBox msgBox;
        msgBox.setWindowTitle(tr("Error receiving number of screens"));
        msgBox.setIcon(QMessageBox::Critical);
        msgBox.setStandardButtons(QMessageBox::Ok);
        msgBox.setText(
            tr("<br><b>SDL_GetNumVideoDisplays failed:</b><br><br>") + QString::fromUtf8(SDL_GetError()) + "<br>");
        msgBox.exec();
        return false;
    }

    screenComboBox->clear();
    mResolutionsPerScreen.clear();
    for (int i = 0; i < displays; i++)
    {
        mResolutionsPerScreen.append(getAvailableResolutions(i));
        screenComboBox->addItem(QString(tr("Screen ")) + QString::number(i + 1));
    }
    screenChanged(0);

    // Disconnect from SDL processes
    quitSDL();

    return true;
}

bool Launcher::GraphicsPage::loadSettings()
{
    mRendererSelector->setCurrentIndex(Settings::video().mRenderer.get() == "vulkan" ? 1 : 0);
    loadGpuSelection();
    if (!setupSDL())
        return false;

    // Visuals

    const int vsync = Settings::video().mVsyncMode;

    vSyncComboBox->setCurrentIndex(vsync);

    const Settings::WindowMode windowMode = Settings::video().mWindowMode;

    windowModeComboBox->setCurrentIndex(static_cast<int>(windowMode));
    handleWindowModeChange(windowMode);

    if (Settings::video().mWindowBorder)
        windowBorderCheckBox->setCheckState(Qt::Checked);

    // aaValue is the actual value (0, 1, 2, 4, 8, 16)
    const int aaValue = Settings::video().mAntialiasing;
    // aaIndex is the index into the allowed values in the pull down.
    const int aaIndex = antiAliasingComboBox->findText(QString::number(aaValue));
    if (aaIndex != -1)
        antiAliasingComboBox->setCurrentIndex(aaIndex);

    const int width = Settings::video().mResolutionX;
    const int height = Settings::video().mResolutionY;
    QString resolution = QString::number(width) + QString(" × ") + QString::number(height);
    screenComboBox->setCurrentIndex(Settings::video().mScreen);

    int resIndex = resolutionComboBox->findText(resolution, Qt::MatchStartsWith);

    if (resIndex != -1)
    {
        standardRadioButton->toggle();
        resolutionComboBox->setCurrentIndex(resIndex);
    }
    else
    {
        customRadioButton->toggle();
        customWidthSpinBox->setValue(width);
        customHeightSpinBox->setValue(height);
    }

    const float fpsLimit = Settings::video().mFramerateLimit;
    if (fpsLimit != 0)
    {
        framerateLimitCheckBox->setCheckState(Qt::Checked);
        framerateLimitSpinBox->setValue(fpsLimit);
    }

    return true;
}

void Launcher::GraphicsPage::saveSettings()
{
    Settings::video().mRenderer.set(mRendererSelector->currentData().toString().toStdString());
    mLauncherSettings.setRenderGpu(mGpuSelector->currentData().toString());
    // Visuals

    Settings::video().mVsyncMode.set(static_cast<SDLUtil::VSyncMode>(vSyncComboBox->currentIndex()));
    Settings::video().mWindowMode.set(static_cast<Settings::WindowMode>(windowModeComboBox->currentIndex()));
    Settings::video().mWindowBorder.set(windowBorderCheckBox->checkState() == Qt::Checked);
    Settings::video().mAntialiasing.set(antiAliasingComboBox->currentText().toInt());

    int cWidth = 0;
    int cHeight = 0;
    if (standardRadioButton->isChecked())
    {
        QRegularExpression resolutionRe("^(\\d+) × (\\d+)");
        QRegularExpressionMatch match = resolutionRe.match(resolutionComboBox->currentText().simplified());
        if (match.hasMatch())
        {
            cWidth = match.captured(1).toInt();
            cHeight = match.captured(2).toInt();
        }
    }
    else
    {
        cWidth = customWidthSpinBox->value();
        cHeight = customHeightSpinBox->value();
    }

    Settings::video().mResolutionX.set(cWidth);
    Settings::video().mResolutionY.set(cHeight);
    Settings::video().mScreen.set(screenComboBox->currentIndex());

    if (framerateLimitCheckBox->checkState() != Qt::Unchecked)
    {
        Settings::video().mFramerateLimit.set(framerateLimitSpinBox->value());
    }
    else if (Settings::video().mFramerateLimit != 0)
    {
        Settings::video().mFramerateLimit.set(0);
    }
}

QStringList Launcher::GraphicsPage::getAvailableResolutions(int screen)
{
    QStringList result;
    SDL_DisplayMode mode;
    int modeIndex, modes = SDL_GetNumDisplayModes(screen);

    if (modes < 0)
    {
        QMessageBox msgBox;
        msgBox.setWindowTitle(tr("Error receiving resolutions"));
        msgBox.setIcon(QMessageBox::Critical);
        msgBox.setStandardButtons(QMessageBox::Ok);
        msgBox.setText(
            tr("<br><b>SDL_GetNumDisplayModes failed:</b><br><br>") + QString::fromUtf8(SDL_GetError()) + "<br>");
        msgBox.exec();
        return result;
    }

    for (modeIndex = 0; modeIndex < modes; modeIndex++)
    {
        if (SDL_GetDisplayMode(screen, modeIndex, &mode) < 0)
        {
            QMessageBox msgBox;
            msgBox.setWindowTitle(tr("Error receiving resolutions"));
            msgBox.setIcon(QMessageBox::Critical);
            msgBox.setStandardButtons(QMessageBox::Ok);
            msgBox.setText(
                tr("<br><b>SDL_GetDisplayMode failed:</b><br><br>") + QString::fromUtf8(SDL_GetError()) + "<br>");
            msgBox.exec();
            return result;
        }

        auto str = Misc::getResolutionText(mode.w, mode.h);
        result.append(QString(str.c_str()));
    }

    result.removeDuplicates();
    return result;
}

QRect Launcher::GraphicsPage::getMaximumResolution()
{
    QRect max;

    for (QScreen* screen : QGuiApplication::screens())
    {
        QRect res = screen->geometry();
        if (res.width() > max.width())
            max.setWidth(res.width() * screen->devicePixelRatio());
        if (res.height() > max.height())
            max.setHeight(res.height() * screen->devicePixelRatio());
    }
    return max;
}

void Launcher::GraphicsPage::screenChanged(int screen)
{
    if (screen >= 0)
    {
        resolutionComboBox->clear();
        resolutionComboBox->addItems(mResolutionsPerScreen[screen]);
    }
}

void Launcher::GraphicsPage::slotFullScreenChanged(int mode)
{
    handleWindowModeChange(static_cast<Settings::WindowMode>(mode));
}

void Launcher::GraphicsPage::handleWindowModeChange(Settings::WindowMode mode)
{
    if (mode == Settings::WindowMode::Fullscreen || mode == Settings::WindowMode::WindowedFullscreen)
    {
        QString customSizeMessage = tr("Custom window size is available only in Windowed mode.");
        QString windowBorderMessage = tr("Window border is available only in Windowed mode.");

        standardRadioButton->toggle();
        customRadioButton->setEnabled(false);
        customWidthSpinBox->setEnabled(false);
        customHeightSpinBox->setEnabled(false);
        windowBorderCheckBox->setEnabled(false);
        windowBorderCheckBox->setToolTip(windowBorderMessage);
        customWidthSpinBox->setToolTip(customSizeMessage);
        customHeightSpinBox->setToolTip(customSizeMessage);
        customRadioButton->setToolTip(customSizeMessage);
    }

    if (mode == Settings::WindowMode::Fullscreen)
    {
        resolutionComboBox->setEnabled(true);
        resolutionComboBox->setToolTip("");
        standardRadioButton->setToolTip("");
    }
    else if (mode == Settings::WindowMode::WindowedFullscreen)
    {
        QString fullScreenMessage = tr("Windowed Fullscreen mode always uses the native display resolution.");

        resolutionComboBox->setEnabled(false);
        resolutionComboBox->setToolTip(fullScreenMessage);
        standardRadioButton->setToolTip(fullScreenMessage);

        // Assume that a first item is a native screen resolution
        resolutionComboBox->setCurrentIndex(0);
    }
    else
    {
        customRadioButton->setEnabled(true);
        customWidthSpinBox->setEnabled(true);
        customHeightSpinBox->setEnabled(true);
        windowBorderCheckBox->setEnabled(true);
        resolutionComboBox->setEnabled(true);
        resolutionComboBox->setToolTip("");
        standardRadioButton->setToolTip("");
        windowBorderCheckBox->setToolTip("");
        customWidthSpinBox->setToolTip("");
        customHeightSpinBox->setToolTip("");
        customRadioButton->setToolTip("");
    }
}

void Launcher::GraphicsPage::slotStandardToggled(bool checked)
{
    if (checked)
    {
        resolutionComboBox->setEnabled(true);
        customWidthSpinBox->setEnabled(false);
        customHeightSpinBox->setEnabled(false);
    }
    else
    {
        resolutionComboBox->setEnabled(false);
        customWidthSpinBox->setEnabled(true);
        customHeightSpinBox->setEnabled(true);
    }
}

void Launcher::GraphicsPage::slotFramerateLimitToggled(bool checked)
{
    framerateLimitSpinBox->setEnabled(checked);
}

void Launcher::GraphicsPage::loadGpuSelection()
{
    mGpus = Config::enumerateRenderGpus();
    mGpuSelector->clear();
    mGpuSelector->addItem(tr("Automatic (system default)"), QString());
    for (const auto& gpu : mGpus)
        if (gpu.mSelectable)
            mGpuSelector->addItem(QStringLiteral("%1 (%2)").arg(gpu.mName, gpu.mId), gpu.mId);
    const QString saved = mLauncherSettings.getRenderGpu();
    int index = mGpuSelector->findData(saved);
    if (index < 0)
    {
        mGpuSelector->addItem(tr("Unavailable GPU (%1) — using Automatic").arg(saved), saved);
        index = mGpuSelector->count() - 1;
    }
    mGpuSelector->setCurrentIndex(index);
    mLastRenderer->setText(tr("Not recorded yet"));
    QFile log(mLogPath);
    if (log.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        // Bound I/O while allowing for startup diagnostics in heavily modded games.
        const QString header = QString::fromUtf8(log.read(256 * 1024));
        const QString marker = header.contains(QStringLiteral("Vulkan Renderer: "))
            ? QStringLiteral("Vulkan Renderer: ")
            : QStringLiteral("OpenGL Renderer: ");
        const auto pos = header.indexOf(marker);
        if (pos >= 0)
        {
            const auto start = pos + marker.size();
            const auto end = header.indexOf('\n', start);
            mLastRenderer->setText(
                (marker.startsWith("Vulkan") ? QStringLiteral("Vulkan: ") : QStringLiteral("OpenGL: "))
                + header.mid(start, end < 0 ? -1 : end - start).trimmed());
        }
    }
}

QProcessEnvironment Launcher::GraphicsPage::gameEnvironment() const
{
    const QString selected = mGpuSelector->currentData().toString();
    for (const auto& gpu : mGpus)
        if (gpu.mId == selected)
            return Config::renderGpuEnvironment(gpu, QProcessEnvironment::systemEnvironment());
    return QProcessEnvironment::systemEnvironment();
}
