#ifndef MWGUI_VOICESWINDOW_H
#define MWGUI_VOICESWINDOW_H

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "windowbase.hpp"

#include "../mwsound/speech.hpp"

namespace MWGui
{
    /// Makes a voice from a recording, with a tool that the player has set up.
    class VoiceRecordingDialog : public WindowModal
    {
    public:
        explicit VoiceRecordingDialog(const std::filesystem::path& directory);

        void onOpen() override;
        void onFrame(float duration) override;

        typedef MyGUI::delegates::MultiDelegate<> EventHandle_Void;
        EventHandle_Void eventVoiceMade;

    private:
        std::filesystem::path mDirectory;
        std::vector<std::filesystem::path> mRecordings;
        std::string mVoice; // being made
        std::intptr_t mProcess = 0;
        bool mPermission = false;

        MyGUI::TextBox* mFolder;
        MyGUI::ListBox* mList;
        MyGUI::EditBox* mName;
        MyGUI::Button* mPermissionButton;
        MyGUI::EditBox* mStatus;
        MyGUI::Button* mMakeButton;

        std::filesystem::path getTool() const;
        void lookForRecordings();
        void update();
        /// The result of the tool, when it has ended.
        std::optional<bool> takeResult();

        void onRecordingSelected(MyGUI::ListBox* sender, size_t index);
        void onNameChanged(MyGUI::EditBox* sender);
        void onPermissionClicked(MyGUI::Widget* sender);
        void onFolderClicked(MyGUI::Widget* sender);
        void onRefreshClicked(MyGUI::Widget* sender);
        void onMakeClicked(MyGUI::Widget* sender);
        void onCloseClicked(MyGUI::Widget* sender);
    };

    /// How words are said that the voices would get wrong.
    class VoiceWordsDialog : public WindowModal
    {
    public:
        VoiceWordsDialog();

        void onOpen() override;
        void onClose() override;
        /// Who speaks in the previews.
        void setVoice(const MWSound::SpeechVoice& voice) { mVoice = voice; }

    private:
        MWSound::SpeechVoice mVoice;
        std::vector<MWSound::Speech::WordInfo> mWords; // as in the list

        MyGUI::EditBox* mFind;
        MyGUI::ListBox* mList;
        MyGUI::EditBox* mWord;
        MyGUI::EditBox* mSpoken;
        MyGUI::Button* mPreviewButton;
        MyGUI::Button* mSaveButton;
        MyGUI::Button* mResetButton;

        /// Lists what is searched for, and selects the word in the box if it is there.
        void fill();
        void update();

        void onFindChanged(MyGUI::EditBox* sender);
        void onWordSelected(MyGUI::ListBox* sender, size_t index);
        void onTextChanged(MyGUI::EditBox* sender);
        void onAccepted(MyGUI::EditBox* sender);
        void onNewClicked(MyGUI::Widget* sender);
        void onPreviewClicked(MyGUI::Widget* sender);
        void onSaveClicked(MyGUI::Widget* sender);
        void onResetClicked(MyGUI::Widget* sender);
        void onCloseClicked(MyGUI::Widget* sender);
    };

    /// Who speaks with which made voice.
    class VoicesWindow : public WindowModal
    {
    public:
        VoicesWindow();

        void onOpen() override;
        void onClose() override;
        bool exit() override;
        void onFrame(float duration) override;

    private:
        struct Who
        {
            std::string mKey; // as in voices.txt
            std::string mKind; // race of a person
            std::string mRace; // id of the race
            std::string mCaption;
            bool mFemale = false;
            bool mPerson = false;
        };

        struct Row
        {
            std::string mVoice;
            MyGUI::Button* mUse;
        };

        struct Group
        {
            std::string mCaption;
            std::vector<Who> mWho;
        };

        std::vector<Group> mGroups;
        std::size_t mGroup = 0;
        std::vector<Who> mWho; // of the group
        std::vector<Row> mRows;
        MWSound::Speech::Choice mChoice;
        std::size_t mSelected = 0;
        bool mChanged = false; // by a slider, and not kept yet
        std::unique_ptr<VoiceRecordingDialog> mRecording;
        std::unique_ptr<VoiceWordsDialog> mWords;

        MyGUI::ComboBox* mGroupList;
        MyGUI::ComboBox* mWhoList;
        MyGUI::EditBox* mText;
        MyGUI::ScrollView* mList;
        MyGUI::TextBox* mFryLabel;
        MyGUI::ScrollBar* mFry;
        MyGUI::TextBox* mPitchLabel;
        MyGUI::ScrollBar* mPitch;
        MyGUI::TextBox* mFormantLabel;
        MyGUI::ScrollBar* mFormant;
        MyGUI::TextBox* mOff;

        void fillGroups();
        void selectGroup(std::size_t index);
        void select(std::size_t index);
        void showVoices();
        void updateRows();
        void updateSliders();
        void keep();
        void newLine();
        MWSound::SpeechVoice getVoice() const;

        void onGroupSelected(MyGUI::ComboBox* sender, size_t index);
        void onWhoSelected(MyGUI::ComboBox* sender, size_t index);
        void onNewLineClicked(MyGUI::Widget* sender);
        void onUseClicked(MyGUI::Widget* sender);
        void onPreviewClicked(MyGUI::Widget* sender);
        void onFryMoved(MyGUI::ScrollBar* sender, size_t position);
        void onPitchMoved(MyGUI::ScrollBar* sender, size_t position);
        void onFormantMoved(MyGUI::ScrollBar* sender, size_t position);
        void onResetClicked(MyGUI::Widget* sender);
        void onAddClicked(MyGUI::Widget* sender);
        void onWordsClicked(MyGUI::Widget* sender);
        void onCloseClicked(MyGUI::Widget* sender);
        void onListWheel(MyGUI::Widget* sender, int rel);
        void onVoiceMade();
    };
}

#endif
