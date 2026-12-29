#include "voiceswindow.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <utility>

#include <MyGUI_Button.h>
#include <MyGUI_ComboBox.h>
#include <MyGUI_EditBox.h>
#include <MyGUI_Gui.h>
#include <MyGUI_InputManager.h>
#include <MyGUI_LanguageManager.h>
#include <MyGUI_LayerManager.h>
#include <MyGUI_ListBox.h>
#include <MyGUI_RenderManager.h>
#include <MyGUI_ScrollBar.h>
#include <MyGUI_ScrollView.h>
#include <MyGUI_TextIterator.h>

#include <SDL_misc.h>

#include <components/debug/debuglog.hpp>
#include <components/esm3/loaddial.hpp>
#include <components/esm3/loadinfo.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/files/conversion.hpp>
#include <components/misc/rng.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/settings/values.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/soundmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwworld/esmstore.hpp"

namespace MWGui
{
    namespace
    {
        constexpr float sMostFry = 1.5f, sLowestPitch = 0.7f, sHighestPitch = 1.4f, sLowestFormant = 0.75f,
                        sHighestFormant = 1.35f;
        constexpr int sRowHeight = 28;
        // Somebody with that many lines of their own is a main character of a mod. Others have far fewer.
        constexpr int sManyLines = 300;

        constexpr std::array<std::string_view, 10> sRaces = { "argonian", "breton", "dark elf", "high elf", "imperial",
            "khajiit", "nord", "orc", "redguard", "wood elf" };

        struct Special
        {
            std::string_view mKey; // as in voices.txt
            std::string_view mName;
            bool mFemale;
        };
        // In the order of the list: the gods, their enemies, people, creatures.
        constexpr Special sSpecial[] = {
            { "vivec_god", "Vivec", false },
            { "almalexia*", "Almalexia", true },
            { "*azura*", "Azura", true },
            { "*sheogorath*", "Sheogorath", false },
            { "*hircine*", "Hircine", false },
            { "*nerevar*", "Nerevar", false },
            { "dagoth_ur*", "Dagoth Ur", false },
            { "*dagoth*", "The Sixth House", false },
            { "yagrum bagarn", "Yagrum Bagarn", false },
            { "divayth fyr", "Divayth Fyr", false },
            { "caius cosades", "Caius Cosades", false },
            { "king hlaalu helseth", "King Helseth", false },
            { "barenziah", "Barenziah", true },
            { "eno hlaalu", "Eno Hlaalu", false },
            { "torasa aram", "Torasa Aram", true },
            { "falco galenus", "Falco Galenus", false },
            { "carnius magius", "Carnius Magius", false },
            { "*goldensaint*", "Golden Saints", true },
            { "*seducer*", "Seducers", true },
            { "*twilight*", "Winged Twilights", true },
            { "*dremora*", "Dremora", false },
            { "*daedroth*", "Daedroths", false },
            { "*scamp*", "Scamps", false },
            { "*ghost*", "Ghosts", false },
            { "*lich*", "Liches", false },
            { "*draugr*", "Draugr", false },
        };

        std::string translate(std::string_view text)
        {
            return MyGUI::LanguageManager::getInstance().replaceTags(MyGUI::UString(text)).asUTF8();
        }

        void showOn(MyGUI::Button* button, bool on)
        {
            button->setCaptionWithReplacing(on ? "#{Interface:On}" : "#{Interface:Off}");
            button->setStateSelected(on);
        }

        std::string getText(const MyGUI::EditBox* box)
        {
            return MyGUI::TextIterator::getOnlyText(box->getCaption()).asUTF8();
        }

        std::string idOf(const ESM::RefId& id)
        {
            const ESM::StringRefId* const name = id.getIf<ESM::StringRefId>();
            return name == nullptr ? std::string() : Misc::StringUtils::lowerCase(name->getValue());
        }

        void openUrl(const std::string& url)
        {
            if (SDL_OpenURL(url.c_str()) != 0)
                Log(Debug::Warning) << "Cannot open " << url << ": " << SDL_GetError();
        }

        /// A name for a voice, with nothing in it that the lists would trip over.
        std::string toVoiceName(std::string_view text)
        {
            std::string result;
            for (const char c : Misc::StringUtils::lowerCase(text))
            {
                if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
                    result += c;
                else if (!result.empty() && result.back() != '_')
                    result += '_';
            }
            while (!result.empty() && result.back() == '_')
                result.pop_back();
            return result.substr(0, 40);
        }
    }

    VoiceRecordingDialog::VoiceRecordingDialog(const std::filesystem::path& directory)
        : WindowModal("openmw_voice_recording.layout")
        , mDirectory(directory)
    {
        getWidget(mFolder, "Folder");
        getWidget(mList, "RecordingList");
        getWidget(mName, "NameEdit");
        getWidget(mPermissionButton, "PermissionButton");
        getWidget(mStatus, "Status");
        getWidget(mGetButton, "GetButton");
        getWidget(mMakeButton, "MakeButton");
        MyGUI::Button *folder, *refresh, *close;
        getWidget(folder, "FolderButton");
        getWidget(refresh, "RefreshButton");
        getWidget(close, "CloseButton");

        mList->eventListChangePosition += MyGUI::newDelegate(this, &VoiceRecordingDialog::onRecordingSelected);
        mName->eventEditTextChange += MyGUI::newDelegate(this, &VoiceRecordingDialog::onNameChanged);
        mPermissionButton->eventMouseButtonClick
            += MyGUI::newDelegate(this, &VoiceRecordingDialog::onPermissionClicked);
        folder->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceRecordingDialog::onFolderClicked);
        refresh->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceRecordingDialog::onRefreshClicked);
        mGetButton->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceRecordingDialog::onGetClicked);
        mMakeButton->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceRecordingDialog::onMakeClicked);
        close->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceRecordingDialog::onCloseClicked);
    }

    void VoiceRecordingDialog::onOpen()
    {
        WindowModal::onOpen();
        center();
        MyGUI::LayerManager::getInstance().upLayerItem(mMainWidget);
        std::error_code error;
        std::filesystem::create_directories(mDirectory / "samples", error);
        mFolder->setCaption(
            MyGUI::TextIterator::toTagsString(Files::pathToUnicodeString(mDirectory / "samples")));
        lookForRecordings();
    }

    std::filesystem::path VoiceRecordingDialog::findWeights() const
    {
        std::filesystem::path result;
        std::uintmax_t most = 1 << 20;
        for (const std::filesystem::path& directory : { mDirectory / "samples", mDirectory })
        {
            std::error_code error;
            for (std::filesystem::directory_iterator i(directory, error), end; !error && i != end; i.increment(error))
            {
                // A browser may have changed the name.
                std::error_code unreadable;
                const std::uintmax_t size
                    = i->path().extension() == ".safetensors" ? i->file_size(unreadable) : 0;
                if (!unreadable && size > most)
                {
                    result = i->path();
                    most = size;
                }
            }
        }
        return result;
    }

    void VoiceRecordingDialog::lookForRecordings()
    {
        constexpr std::size_t most = 1000;
        const std::filesystem::path samples = mDirectory / "samples";
        mRecordings.clear();
        std::error_code error;
        std::filesystem::recursive_directory_iterator i(
            samples, std::filesystem::directory_options::follow_directory_symlink, error);
        for (const std::filesystem::recursive_directory_iterator end; !error && i != end && mRecordings.size() < most;
             i.increment(error))
        {
            const std::string kind = Misc::StringUtils::lowerCase(Files::pathToUnicodeString(i->path().extension()));
            for (const std::string_view known : { ".wav", ".mp3", ".flac", ".ogg", ".opus", ".m4a" })
                if (kind == known)
                    mRecordings.push_back(i->path());
        }
        std::sort(mRecordings.begin(), mRecordings.end());

        mList->removeAllItems();
        for (const std::filesystem::path& path : mRecordings)
            mList->addItem(MyGUI::TextIterator::toTagsString(
                Files::pathToUnicodeString(path.lexically_relative(samples))));
        mList->setIndexSelected(MyGUI::ITEM_NONE);
        mName->setCaption({});
        mPermission = false;
        const bool ready = !findWeights().empty();
        mGetButton->setVisible(!ready);
        if (!mMaking.valid())
            mStatus->setCaptionWithReplacing(!ready ? "#{OMWEngine:VoicesNoModel}"
                    : mRecordings.empty()           ? "#{OMWEngine:VoicesNothing}"
                                                    : "#{OMWEngine:VoicesMoods}");
        update();
    }

    void VoiceRecordingDialog::update()
    {
        showOn(mPermissionButton, mPermission);
        mMakeButton->setEnabled(!mMaking.valid() && mPermission && mList->getIndexSelected() < mRecordings.size()
            && !toVoiceName(getText(mName)).empty() && !findWeights().empty());
    }

    void VoiceRecordingDialog::onRecordingSelected(MyGUI::ListBox* /*sender*/, size_t index)
    {
        // Asked for every speaker anew.
        mPermission = false;
        if (index < mRecordings.size())
            mName->setCaption(toVoiceName(Files::pathToUnicodeString(mRecordings[index].stem())));
        update();
    }

    void VoiceRecordingDialog::onNameChanged(MyGUI::EditBox* /*sender*/)
    {
        update();
    }

    void VoiceRecordingDialog::onPermissionClicked(MyGUI::Widget* /*sender*/)
    {
        mPermission = !mPermission;
        update();
    }

    void VoiceRecordingDialog::onFolderClicked(MyGUI::Widget* /*sender*/)
    {
        std::string url = "file://";
#ifdef _WIN32
        url += '/';
#endif
        for (const char c : Files::pathToUnicodeString(mDirectory / "samples"))
        {
            if (c == '\\')
                url += '/';
            else if (static_cast<unsigned char>(c) <= ' ' || static_cast<unsigned char>(c) >= 127
                || std::string_view("%#?\"<>").find(c) != std::string_view::npos)
                url += std::format("%{:02X}", static_cast<unsigned>(static_cast<unsigned char>(c)));
            else
                url += c;
        }
        openUrl(url);
    }

    void VoiceRecordingDialog::onRefreshClicked(MyGUI::Widget* /*sender*/)
    {
        lookForRecordings();
    }

    void VoiceRecordingDialog::onGetClicked(MyGUI::Widget* /*sender*/)
    {
        openUrl("https://huggingface.co/kyutai/pocket-tts/blob/db04f0e653473e5c7333c69686ac92b7460b0c1d/languages/"
                "english_18m_refl_2026-10/model.safetensors");
    }

    void VoiceRecordingDialog::onCloseClicked(MyGUI::Widget* /*sender*/)
    {
        setVisible(false);
    }

    void VoiceRecordingDialog::onMakeClicked(MyGUI::Widget* /*sender*/)
    {
        const std::size_t index = mList->getIndexSelected();
        const std::filesystem::path weights = findWeights();
        if (mMaking.valid() || !mPermission || index >= mRecordings.size() || weights.empty())
            return;

        // Never in the place of a voice that is there.
        const std::string wanted = toVoiceName(getText(mName));
        mVoice = wanted;
        const std::vector<MWSound::Speech::VoiceInfo> voices
            = MWBase::Environment::get().getSoundManager()->getSpeech()->getVoices();
        for (int i = 2; std::ranges::any_of(voices, [&](const auto& voice) { return voice.mName == mVoice; }); ++i)
            mVoice = wanted + "_" + std::to_string(i);

        Log(Debug::Info) << "Making the voice " << mVoice << " from " << mRecordings[index];
        mMaking = std::async(std::launch::async, &MWSound::Speech::makeVoice,
            MWBase::Environment::get().getSoundManager()->getSpeech()->getDirectory(), mDirectory, mRecordings[index],
            weights, mVoice);
        mStatus->setCaptionWithReplacing("#{OMWEngine:VoicesMaking}");
        update();
    }

    void VoiceRecordingDialog::onFrame(float /*duration*/)
    {
        if (!mMaking.valid() || mMaking.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        const std::string error = mMaking.get();
        if (error.empty())
        {
            Log(Debug::Info) << "Making the voice " << mVoice << " is done";
            mStatus->setCaptionWithReplacing("#{OMWEngine:VoicesMade}");
        }
        else
        {
            Log(Debug::Error) << "Making the voice " << mVoice << " failed: " << error;
            // What comes after the first colon is for the log.
            mStatus->setCaption(MyGUI::TextIterator::toTagsString(
                translate("#{OMWEngine:VoicesFailed}") + " " + error.substr(0, error.find(": ")) + "."));
        }
        mPermission = false;
        update();
        if (error.empty())
            eventVoiceMade();
    }

    VoiceWordsDialog::VoiceWordsDialog()
        : WindowModal("openmw_voice_words.layout")
    {
        getWidget(mFind, "FindEdit");
        getWidget(mList, "WordList");
        getWidget(mWord, "WordEdit");
        getWidget(mSpoken, "SpokenEdit");
        getWidget(mPreviewButton, "PreviewButton");
        getWidget(mSaveButton, "SaveButton");
        getWidget(mResetButton, "ResetButton");
        MyGUI::Button *newButton, *close;
        getWidget(newButton, "NewButton");
        getWidget(close, "CloseButton");

        mFind->eventEditTextChange += MyGUI::newDelegate(this, &VoiceWordsDialog::onFindChanged);
        mList->eventListChangePosition += MyGUI::newDelegate(this, &VoiceWordsDialog::onWordSelected);
        for (MyGUI::EditBox* const box : { mWord, mSpoken })
        {
            box->eventEditTextChange += MyGUI::newDelegate(this, &VoiceWordsDialog::onTextChanged);
            box->eventEditSelectAccept += MyGUI::newDelegate(this, &VoiceWordsDialog::onAccepted);
        }
        newButton->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceWordsDialog::onNewClicked);
        mPreviewButton->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceWordsDialog::onPreviewClicked);
        mSaveButton->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceWordsDialog::onSaveClicked);
        mResetButton->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceWordsDialog::onResetClicked);
        close->eventMouseButtonClick += MyGUI::newDelegate(this, &VoiceWordsDialog::onCloseClicked);
    }

    void VoiceWordsDialog::onOpen()
    {
        WindowModal::onOpen();
        center();
        MyGUI::LayerManager::getInstance().upLayerItem(mMainWidget);
        for (MyGUI::EditBox* const box : { mFind, mWord, mSpoken })
            box->setCaption({});
        fill();
    }

    void VoiceWordsDialog::onClose()
    {
        MWBase::Environment::get().getSoundManager()->stopPreview();
        WindowModal::onClose();
    }

    void VoiceWordsDialog::fill()
    {
        const std::string find = Misc::StringUtils::lowerCase(getText(mFind));
        const std::string word = MWSound::Speech::toWord(getText(mWord));
        mWords = MWBase::Environment::get().getSoundManager()->getSpeech()->getWords();
        std::erase_if(mWords, [&](const MWSound::Speech::WordInfo& info) {
            return Misc::StringUtils::lowerCase(info.mWord).find(find) == std::string::npos
                && Misc::StringUtils::lowerCase(info.mSpoken).find(find) == std::string::npos;
        });
        // The player's own first. The others are in order already.
        std::stable_partition(mWords.begin(), mWords.end(), [](const auto& info) { return info.mOwn; });

        const std::string own = translate("#{OMWEngine:VoicesOwn}");
        mList->removeAllItems();
        std::size_t selected = MyGUI::ITEM_NONE;
        for (std::size_t i = 0; i < mWords.size(); ++i)
        {
            const MWSound::Speech::WordInfo& info = mWords[i];
            mList->addItem(MyGUI::TextIterator::toTagsString(
                info.mWord + " = " + info.mSpoken + (info.mOwn ? "   (" + own + ")" : std::string())));
            if (Misc::StringUtils::ciEqual(info.mWord, word))
                selected = i;
        }
        mList->setIndexSelected(selected);
        if (selected != MyGUI::ITEM_NONE)
            mList->beginToItemAt(selected);
        update();
    }

    void VoiceWordsDialog::update()
    {
        const std::string word = MWSound::Speech::toWord(getText(mWord));
        mPreviewButton->setEnabled(!word.empty());
        mSaveButton->setEnabled(!word.empty());
        bool own = false, given = true;
        for (const MWSound::Speech::WordInfo& info :
            MWBase::Environment::get().getSoundManager()->getSpeech()->getWords())
            if (info.mOwn && Misc::StringUtils::ciEqual(info.mWord, word))
            {
                own = true;
                given = info.mGiven;
            }
        mResetButton->setCaptionWithReplacing(given ? "#{OMWEngine:VoicesReset}" : "#{OMWEngine:WordsRemove}");
        mResetButton->setEnabled(own);
    }

    void VoiceWordsDialog::onFindChanged(MyGUI::EditBox* /*sender*/)
    {
        fill();
    }

    void VoiceWordsDialog::onWordSelected(MyGUI::ListBox* /*sender*/, size_t index)
    {
        if (index >= mWords.size())
            return;
        mWord->setCaption(MyGUI::TextIterator::toTagsString(mWords[index].mWord));
        mSpoken->setCaption(MyGUI::TextIterator::toTagsString(mWords[index].mSpoken));
        update();
    }

    void VoiceWordsDialog::onTextChanged(MyGUI::EditBox* /*sender*/)
    {
        update();
    }

    void VoiceWordsDialog::onAccepted(MyGUI::EditBox* /*sender*/)
    {
        onSaveClicked(nullptr);
    }

    void VoiceWordsDialog::onNewClicked(MyGUI::Widget* /*sender*/)
    {
        for (MyGUI::EditBox* const box : { mFind, mWord, mSpoken })
            box->setCaption({});
        fill();
        MyGUI::InputManager::getInstance().setKeyFocusWidget(mWord);
    }

    void VoiceWordsDialog::onPreviewClicked(MyGUI::Widget* /*sender*/)
    {
        const std::string word = MWSound::Speech::toWord(getText(mWord));
        MWBase::SoundManager& sound = *MWBase::Environment::get().getSoundManager();
        // Alone, and as it comes in a sentence.
        sound.getSpeech()->tryWord(word, getText(mSpoken),
            [&] { sound.previewVoice(mVoice, word + ". Have you heard of " + word + "?"); });
    }

    void VoiceWordsDialog::onSaveClicked(MyGUI::Widget* /*sender*/)
    {
        const std::string word = MWSound::Speech::toWord(getText(mWord));
        if (!MWBase::Environment::get().getSoundManager()->getSpeech()->setWord(word, getText(mSpoken)))
            return;
        mWord->setCaption(MyGUI::TextIterator::toTagsString(word));
        mFind->setCaption({});
        fill();
    }

    void VoiceWordsDialog::onResetClicked(MyGUI::Widget* /*sender*/)
    {
        MWBase::Environment::get().getSoundManager()->getSpeech()->resetWord(getText(mWord));
        fill();
        const std::size_t index = mList->getIndexSelected();
        if (index < mWords.size())
            onWordSelected(mList, index);
        else
            onNewClicked(nullptr);
    }

    void VoiceWordsDialog::onCloseClicked(MyGUI::Widget* /*sender*/)
    {
        setVisible(false);
    }

    VoicesWindow::VoicesWindow()
        : WindowModal("openmw_voices_window.layout")
    {
        getWidget(mGroupList, "GroupList");
        getWidget(mWhoList, "WhoList");
        getWidget(mText, "TextEdit");
        getWidget(mList, "VoiceList");
        getWidget(mFryLabel, "FryLabel");
        getWidget(mFry, "FrySlider");
        getWidget(mPitchLabel, "PitchLabel");
        getWidget(mPitch, "PitchSlider");
        getWidget(mFormantLabel, "FormantLabel");
        getWidget(mFormant, "FormantSlider");
        getWidget(mOff, "OffText");
        MyGUI::Button *newLineButton, *preview, *reset, *add, *words, *close;
        getWidget(newLineButton, "NewLineButton");
        getWidget(preview, "PreviewButton");
        getWidget(reset, "ResetButton");
        getWidget(add, "AddButton");
        getWidget(words, "WordsButton");
        getWidget(close, "CloseButton");

        mGroupList->eventComboChangePosition += MyGUI::newDelegate(this, &VoicesWindow::onGroupSelected);
        mWhoList->eventComboChangePosition += MyGUI::newDelegate(this, &VoicesWindow::onWhoSelected);
        mFry->eventScrollChangePosition += MyGUI::newDelegate(this, &VoicesWindow::onFryMoved);
        mPitch->eventScrollChangePosition += MyGUI::newDelegate(this, &VoicesWindow::onPitchMoved);
        mFormant->eventScrollChangePosition += MyGUI::newDelegate(this, &VoicesWindow::onFormantMoved);
        preview->eventMouseButtonClick += MyGUI::newDelegate(this, &VoicesWindow::onPreviewClicked);
        newLineButton->eventMouseButtonClick += MyGUI::newDelegate(this, &VoicesWindow::onNewLineClicked);
        reset->eventMouseButtonClick += MyGUI::newDelegate(this, &VoicesWindow::onResetClicked);
        words->eventMouseButtonClick += MyGUI::newDelegate(this, &VoicesWindow::onWordsClicked);
        add->eventMouseButtonClick += MyGUI::newDelegate(this, &VoicesWindow::onAddClicked);
        close->eventMouseButtonClick += MyGUI::newDelegate(this, &VoicesWindow::onCloseClicked);
    }

    void VoicesWindow::onOpen()
    {
        WindowModal::onOpen();
        // The list gives way on a small screen.
        constexpr int height = 600, least = 420;
        const int room = MyGUI::RenderManager::getInstance().getViewSize().height - 8;
        mMainWidget->setSize(mMainWidget->getWidth(), std::clamp(room, least, height));
        center();
        MyGUI::LayerManager::getInstance().upLayerItem(mMainWidget);
        mOff->setVisible(!Settings::sound().mSpokenDialogue);
        const std::string group = mGroup < mGroups.size() ? mGroups[mGroup].mCaption : std::string();
        const std::string who = mSelected < mWho.size() ? mWho[mSelected].mKey : std::string();
        fillGroups();
        std::size_t index = 0;
        for (std::size_t i = 0; i < mGroups.size(); ++i)
            if (mGroups[i].mCaption == group)
                index = i;
        selectGroup(index);
        for (std::size_t i = 0; i < mWho.size(); ++i)
            if (mWho[i].mKey == who)
                select(i);
    }

    bool VoicesWindow::exit()
    {
        // Closes the list of people, which would stay open without its window. It has to lose the mouse first, or it
        // takes this for a click on itself.
        MyGUI::InputManager::getInstance()._resetMouseFocusWidget();
        MyGUI::InputManager::getInstance().resetKeyFocusWidget();
        return true;
    }

    void VoicesWindow::onClose()
    {
        keep();
        MWBase::Environment::get().getSoundManager()->stopPreview();
        WindowModal::onClose();
    }

    void VoicesWindow::onFrame(float duration)
    {
        // Also when its window was closed in the meantime.
        if (mRecording != nullptr)
            mRecording->onFrame(duration);
    }

    void VoicesWindow::fillGroups()
    {
        const std::string men = translate("#{OMWEngine:VoicesMen}"), women = translate("#{OMWEngine:VoicesWomen}");
        const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();
        const auto isListed = [](const std::string& id) {
            // The placeholders of the game have lines too.
            return id == "player" || id == "dialog placeholder"
                || std::ranges::any_of(sSpecial, [&](const Special& special) { return special.mKey == id; });
        };
        const auto addPerson = [&](std::vector<Who>& to, const std::string& id, const std::string& name, bool female) {
            Who who{ id, {}, {}, name, female, true };
            if (const ESM::NPC* const npc = store.get<ESM::NPC>().search(ESM::RefId::stringRefId(id)))
            {
                who.mFemale = !npc->isMale();
                who.mRace = idOf(npc->mRace);
                who.mKind = who.mRace + (who.mFemale ? " f" : " m");
            }
            to.push_back(std::move(who));
        };
        const auto sort = [](std::vector<Who>& some) {
            std::stable_sort(
                some.begin(), some.end(), [](const Who& a, const Who& b) { return a.mCaption < b.mCaption; });
        };

        // Who there is of every race, to leave out those nobody belongs to.
        struct People
        {
            int mCount = 0;
            std::map<std::string, int> mNames;
        };
        std::map<std::string, People> people;
        for (const ESM::NPC& npc : store.get<ESM::NPC>())
        {
            People& some = people[idOf(npc.mRace) + (npc.isMale() ? " m" : " f")];
            ++some.mCount;
            ++some.mNames[npc.mName];
        }

        mGroups.clear();
        Group last{ translate("#{OMWEngine:VoicesLast}"), {} }, races{ translate("#{OMWEngine:VoicesRaces}"), {} },
            special{ translate("#{OMWEngine:VoicesSpecial}"), {} }, mods{ translate("#{OMWEngine:VoicesMods}"), {} };

        const MWWorld::Store<ESM::Race>& all = store.get<ESM::Race>();
        std::vector<std::string> alone; // races made for one person
        std::vector<Who> characters;
        for (const ESM::Race& race : all)
        {
            const std::string id = idOf(race.mId);
            if (id.empty() || id.find_first_of("=;*") != std::string::npos)
                continue;
            const bool usual = std::ranges::find(sRaces, id) != sRaces.end();
            std::string name = race.mName.empty() ? id : race.mName;
            // Mods bring races with the same name.
            if (!usual && Misc::StringUtils::lowerCase(name) != id
                && std::ranges::any_of(all, [&](const ESM::Race& other) {
                       return other.mId != race.mId && Misc::StringUtils::ciEqual(other.mName, race.mName);
                   }))
                name += " (" + id + ")";
            for (const bool female : { false, true })
            {
                const std::string key = id + (female ? " f" : " m");
                std::string person;
                const auto some = people.find(key);
                if (!usual)
                {
                    if (some == people.end())
                        continue;
                    // Somebody important who is there several times, at different ages for instance.
                    for (const auto& [one, count] : some->second.mNames)
                        if (!one.empty() && count > 1 && count * 2 > some->second.mCount)
                        {
                            person = one + ", " + (race.mName.empty() ? id : race.mName);
                            alone.push_back(key);
                        }
                }
                if (person.empty())
                    (usual ? races : mods)
                        .mWho.push_back({ key, {}, id, name + ", " + (female ? women : men), female, false });
                else
                    characters.push_back({ key, {}, id, person, female, false });
            }
        }
        sort(races.mWho);
        sort(mods.mWho);
        const std::string others = translate("#{OMWEngine:VoicesEveryoneElse}");
        races.mWho.push_back({ "default m", {}, {}, others + ", " + men, false, false });
        races.mWho.push_back({ "default f", {}, {}, others + ", " + women, true, false });

        for (const Special& one : sSpecial)
            addPerson(special.mWho, std::string(one.mKey), std::string(one.mName), one.mFemale);

        std::map<ESM::RefId, int> lines;
        for (const ESM::Dialogue& dialogue : store.get<ESM::Dialogue>())
            if (dialogue.mType != ESM::Dialogue::Journal)
                for (const ESM::DialInfo& info : dialogue.mInfo)
                    if (!info.mActor.empty())
                        ++lines[info.mActor];
        for (const auto& [actor, count] : lines)
        {
            const std::string id = idOf(actor);
            const ESM::NPC* const npc = count < sManyLines ? nullptr : store.get<ESM::NPC>().search(actor);
            if (npc == nullptr || id.empty() || id.find_first_of("=;*#") != std::string::npos || isListed(id)
                || std::ranges::find(alone, idOf(npc->mRace) + (npc->isMale() ? " m" : " f")) != alone.end())
                continue;
            addPerson(characters, id, npc->mName.empty() ? id : npc->mName, false);
        }
        sort(characters);
        mods.mWho.insert(mods.mWho.end(), characters.begin(), characters.end());

        const MWBase::SoundManager::LastSpeaker& speaker
            = MWBase::Environment::get().getSoundManager()->getLastSpeaker();
        const std::string id = Misc::StringUtils::lowerCase(speaker.mId);
        if (!id.empty() && id.find_first_of("=;*#") == std::string::npos)
            addPerson(last.mWho, id, speaker.mName.empty() ? id : speaker.mName, speaker.mFemale);

        for (Group* const group : { &races, &special, &mods, &last })
            if (!group->mWho.empty())
                mGroups.push_back(std::move(*group));
        mGroupList->removeAllItems();
        for (const Group& group : mGroups)
            mGroupList->addItem(MyGUI::TextIterator::toTagsString(group.mCaption));
    }

    void VoicesWindow::selectGroup(std::size_t index)
    {
        keep();
        mGroup = index;
        mGroupList->setIndexSelected(index);
        mWho = mGroups[index].mWho;
        mWhoList->removeAllItems();
        for (const Who& who : mWho)
            mWhoList->addItem(MyGUI::TextIterator::toTagsString(who.mCaption));
        select(0);
    }

    void VoicesWindow::select(std::size_t index)
    {
        keep();
        mSelected = index;
        mWhoList->setIndexSelected(index);
        const Who& who = mWho[index];
        mChoice = MWBase::Environment::get().getSoundManager()->getSpeech()->getChoice(
            who.mKey, who.mKind, who.mFemale);
        showVoices();
        updateSliders();
        newLine();
    }

    void VoicesWindow::showVoices()
    {
        while (mList->getChildCount() > 0)
            MyGUI::Gui::getInstance().destroyWidget(mList->getChildAt(0));
        mRows.clear();

        std::vector<MWSound::Speech::VoiceInfo> voices
            = MWBase::Environment::get().getSoundManager()->getSpeech()->getVoices();
        std::stable_sort(voices.begin(), voices.end(), [&](const auto& a, const auto& b) {
            const auto order = [&](const auto& voice) { return voice.mName == mChoice.mVoice ? 0 : voice.mOwn ? 1 : 2; };
            return order(a) < order(b);
        });

        mList->setVisibleVScroll(false);
        const int width = mList->getWidth() - 24, height = static_cast<int>(voices.size()) * sRowHeight;
        mList->setCanvasSize(width, std::max(height, mList->getHeight()));
        mList->setVisibleVScroll(true);
        mList->setViewOffset({});
        const std::string own = translate("#{OMWEngine:VoicesOwn}");
        int top = 0;
        for (const MWSound::Speech::VoiceInfo& voice : voices)
        {
            Row& row = mRows.emplace_back();
            row.mVoice = voice.mName;
            row.mUse = mList->createWidget<MyGUI::Button>("MW_Button", { 4, top + 2, 74, 24 }, MyGUI::Align::Default);
            row.mUse->eventMouseButtonClick += MyGUI::newDelegate(this, &VoicesWindow::onUseClicked);
            const auto addText = [&](std::string_view skin, const std::string& text, int left, int right) {
                MyGUI::TextBox* const box = mList->createWidget<MyGUI::TextBox>(std::string(skin),
                    { left, top + 5, right - left, sRowHeight - 8 }, MyGUI::Align::Default);
                box->setCaption(MyGUI::TextIterator::toTagsString(text));
                box->setNeedMouseFocus(false);
            };
            addText("NormalText", voice.mName, 88, 258);
            addText("SandText", voice.mOwn ? own : voice.mDescription, 262, width - 4);
            row.mUse->setUserData(voice.mName);
            row.mUse->eventMouseWheel += MyGUI::newDelegate(this, &VoicesWindow::onListWheel);
            top += sRowHeight;
        }
        updateRows();
    }

    void VoicesWindow::updateRows()
    {
        for (const Row& row : mRows)
        {
            const bool used = row.mVoice == mChoice.mVoice;
            row.mUse->setCaptionWithReplacing(used ? "#{OMWEngine:VoicesUsed}" : "#{OMWEngine:VoicesUse}");
            row.mUse->setStateSelected(used);
        }
    }

    void VoicesWindow::updateSliders()
    {
        const auto place = [](MyGUI::ScrollBar* bar, float part) {
            bar->setScrollPosition(
                static_cast<std::size_t>(std::lround(std::clamp(part, 0.f, 1.f) * (bar->getScrollRange() - 1))));
        };
        place(mFry, mChoice.mThroat.mFry / sMostFry);
        place(mPitch, (mChoice.mThroat.mPitch - sLowestPitch) / (sHighestPitch - sLowestPitch));
        place(mFormant, (mChoice.mThroat.mFormant - sLowestFormant) / (sHighestFormant - sLowestFormant));
        mFryLabel->setCaption(
            std::format("{}: {:.0f} %", translate("#{OMWEngine:VoicesFry}"), mChoice.mThroat.mFry * 100));
        mPitchLabel->setCaption(
            std::format("{}: {:.0f} %", translate("#{OMWEngine:VoicesPitch}"), mChoice.mThroat.mPitch * 100));
        mFormantLabel->setCaption(
            std::format("{}: {:.0f} %", translate("#{OMWEngine:VoicesFormant}"), mChoice.mThroat.mFormant * 100));
    }

    void VoicesWindow::keep()
    {
        if (std::exchange(mChanged, false) && mSelected < mWho.size())
            MWBase::Environment::get().getSoundManager()->getSpeech()->setChoice(mWho[mSelected].mKey, mChoice);
    }

    void VoicesWindow::newLine()
    {
        const Who& who = mWho[mSelected];
        // The more a line belongs to who speaks, the better.
        std::array<std::vector<const std::string*>, 3> lines;
        const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();
        const bool modded = !who.mPerson && !who.mRace.empty() && std::ranges::find(sRaces, who.mRace) == sRaces.end();
        const auto isOfRace = [&](const ESM::RefId& actor) {
            const ESM::NPC* const npc = store.get<ESM::NPC>().search(actor);
            return npc != nullptr && npc->isMale() != who.mFemale && idOf(npc->mRace) == who.mRace;
        };
        for (const ESM::Dialogue& dialogue : store.get<ESM::Dialogue>())
        {
            if (dialogue.mType != ESM::Dialogue::Topic && dialogue.mType != ESM::Dialogue::Greeting)
                continue;
            for (const ESM::DialInfo& info : dialogue.mInfo)
            {
                const std::string& text = info.mResponse;
                // Without names to fill in, and neither a word nor a speech.
                if (text.size() < 40 || text.size() > 220 || text.find_first_of("%@#*[<") != std::string::npos)
                    continue;
                if (info.mData.mGender != ESM::DialInfo::NA
                    && (info.mData.mGender == ESM::DialInfo::Female) != who.mFemale)
                    continue;
                if (who.mPerson && !info.mActor.empty() && MWSound::Speech::fits(who.mKey, idOf(info.mActor)))
                    lines[0].push_back(&text);
                else if (modded && !info.mActor.empty() && isOfRace(info.mActor))
                    lines[0].push_back(&text);
                else if (info.mActor.empty() && !who.mRace.empty() && idOf(info.mRace) == who.mRace)
                    lines[1].push_back(&text);
                else if (info.mActor.empty() && info.mRace.empty())
                    lines[2].push_back(&text);
            }
        }
        for (const std::vector<const std::string*>& some : lines)
            if (!some.empty())
            {
                mText->setCaption(MyGUI::TextIterator::toTagsString(*some[Misc::Rng::rollDice(some.size())]));
                return;
            }
        mText->setCaption("Welcome, outlander. Speak quickly, or leave me to my work.");
    }

    void VoicesWindow::onGroupSelected(MyGUI::ComboBox* /*sender*/, size_t index)
    {
        if (index < mGroups.size())
            selectGroup(index);
    }

    void VoicesWindow::onWhoSelected(MyGUI::ComboBox* /*sender*/, size_t index)
    {
        if (index < mWho.size())
            select(index);
    }

    void VoicesWindow::onNewLineClicked(MyGUI::Widget* /*sender*/)
    {
        newLine();
    }

    void VoicesWindow::onUseClicked(MyGUI::Widget* sender)
    {
        const std::string& voice = *sender->getUserData<std::string>();
        if (voice == mChoice.mVoice)
            return;
        // The settings belong to the voice they were made for. Nobody knows what another one needs, least of all a
        // recording of the player's. An effect belongs to who speaks.
        const Who& who = mWho[mSelected];
        MWSound::Speech& speech = *MWBase::Environment::get().getSoundManager()->getSpeech();
        const MWSound::Speech::Choice given = speech.getGivenChoice(who.mKey, who.mKind, who.mFemale);
        if (voice == given.mVoice)
            mChoice = given;
        else
        {
            mChoice = {};
            mChoice.mVoice = voice;
            mChoice.mEffect = given.mEffect;
        }
        mChanged = true;
        keep();
        updateRows();
        updateSliders();
    }

    void VoicesWindow::onPreviewClicked(MyGUI::Widget* /*sender*/)
    {
        MWBase::Environment::get().getSoundManager()->previewVoice(getVoice(), getText(mText));
    }

    MWSound::SpeechVoice VoicesWindow::getVoice() const
    {
        return { mChoice.mVoice, 1.f, mChoice.mThroat, mChoice.mEffect, mChoice.mExact, mChoice.mMood };
    }

    void VoicesWindow::onFryMoved(MyGUI::ScrollBar* sender, size_t position)
    {
        // In steps of 5 percent.
        mChoice.mThroat.mFry = std::round(position * sMostFry / (sender->getScrollRange() - 1) * 20) / 20;
        mChanged = true;
        updateSliders();
    }

    void VoicesWindow::onPitchMoved(MyGUI::ScrollBar* sender, size_t position)
    {
        const float pitch = sLowestPitch + position * (sHighestPitch - sLowestPitch) / (sender->getScrollRange() - 1);
        mChoice.mThroat.mPitch = std::round(pitch * 100) / 100;
        mChanged = true;
        updateSliders();
    }

    void VoicesWindow::onFormantMoved(MyGUI::ScrollBar* sender, size_t position)
    {
        const float formant
            = sLowestFormant + position * (sHighestFormant - sLowestFormant) / (sender->getScrollRange() - 1);
        mChoice.mThroat.mFormant = std::round(formant * 100) / 100;
        mChanged = true;
        updateSliders();
    }

    void VoicesWindow::onResetClicked(MyGUI::Widget* /*sender*/)
    {
        mChanged = false;
        MWBase::Environment::get().getSoundManager()->getSpeech()->resetChoice(mWho[mSelected].mKey);
        const std::string text = getText(mText);
        select(mSelected);
        mText->setCaption(MyGUI::TextIterator::toTagsString(text));
    }

    void VoicesWindow::onAddClicked(MyGUI::Widget* /*sender*/)
    {
        if (mRecording == nullptr)
        {
            mRecording = std::make_unique<VoiceRecordingDialog>(
                MWBase::Environment::get().getSoundManager()->getSpeech()->getUserDirectory());
            mRecording->eventVoiceMade += MyGUI::newDelegate(this, &VoicesWindow::onVoiceMade);
        }
        mRecording->setVisible(true);
    }

    void VoicesWindow::onWordsClicked(MyGUI::Widget* /*sender*/)
    {
        // Saving a word reads all the lists again.
        keep();
        if (mWords == nullptr)
            mWords = std::make_unique<VoiceWordsDialog>();
        mWords->setVoice(getVoice());
        mWords->setVisible(true);
    }

    void VoicesWindow::onVoiceMade()
    {
        keep();
        MWBase::Environment::get().getSoundManager()->getSpeech()->reload();
        showVoices();
    }

    void VoicesWindow::onListWheel(MyGUI::Widget* /*sender*/, int rel)
    {
        const int least = std::min(0, mList->getHeight() - mList->getCanvasSize().height);
        mList->setViewOffset({ 0, std::clamp(mList->getViewOffset().top + rel / 2, least, 0) });
    }

    void VoicesWindow::onCloseClicked(MyGUI::Widget* /*sender*/)
    {
        setVisible(false);
    }
}
