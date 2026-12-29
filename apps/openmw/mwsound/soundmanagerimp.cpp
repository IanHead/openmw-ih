#include "soundmanagerimp.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <unordered_map>

#include <osg/Matrixf>

#include <components/debug/debuglog.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loaddial.hpp>
#include <components/esm3/loadinfo.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadregn.hpp>
#include <components/esm3/loadsndg.hpp>
#include <components/esm3/loadsoun.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/misc/rng.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/sceneutil/textkeymap.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/pathutil.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/statemanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"

#include "../mwmechanics/actorutil.hpp"
#include "../mwmechanics/creaturestats.hpp"

#include "../mwrender/animation.hpp"

#include "constants.hpp"
#include "ffmpegdecoder.hpp"
#include "headcache.hpp"
#include "openaloutput.hpp"
#include "sound.hpp"
#include "soundbuffer.hpp"
#include "sounddecoder.hpp"
#include "soundoutput.hpp"
#include "warmqueue.hpp"

namespace MWSound
{
    namespace
    {
        constexpr float sMinUpdateInterval = 1.0f / 30.0f;
        constexpr float sSfxFadeInDuration = 1.0f;
        constexpr float sSfxFadeOutDuration = 1.0f;
        constexpr float sSoundCullDistance = 2000.f;

        WaterSoundUpdaterSettings makeWaterSoundUpdaterSettings()
        {
            WaterSoundUpdaterSettings settings;

            settings.mNearWaterRadius = Fallback::Map::getInt("Water_NearWaterRadius");
            settings.mNearWaterPoints = Fallback::Map::getInt("Water_NearWaterPoints");
            settings.mNearWaterIndoorTolerance = Fallback::Map::getFloat("Water_NearWaterIndoorTolerance");
            settings.mNearWaterOutdoorTolerance = Fallback::Map::getFloat("Water_NearWaterOutdoorTolerance");
            settings.mNearWaterIndoorID = ESM::RefId::stringRefId(Fallback::Map::getString("Water_NearWaterIndoorID"));
            settings.mNearWaterOutdoorID
                = ESM::RefId::stringRefId(Fallback::Map::getString("Water_NearWaterOutdoorID"));

            return settings;
        }

        float initialFadeVolume(float squaredDist, SoundBuffer* sfx, Type type, PlayMode mode)
        {
            // If a sound is farther away than its maximum distance, start playing it with a zero fade volume.
            // It can still become audible once the player moves closer.
            const float maxDist = sfx->getMaxDist();
            if (squaredDist > (maxDist * maxDist))
                return 0.0f;

            // This is a *heuristic* that causes environment sounds to fade in. The idea is the following:
            // - Only looped sounds playing through the effects channel are environment sounds
            // - Do not fade in sounds if the player is already so close that the sound plays at maximum volume
            const float minDist = sfx->getMinDist();
            if ((squaredDist > (minDist * minDist)) && (type == Type::Sfx) && (mode & PlayMode::Loop))
                return 0.0f;

            return 1.0;
        }

        // Gets the combined volume settings for the given sound type
        float volumeFromType(Type type)
        {
            float volume = Settings::sound().mMasterVolume;

            switch (type)
            {
                case Type::Sfx:
                    volume *= Settings::sound().mSfxVolume;
                    break;
                case Type::Voice:
                    volume *= Settings::sound().mVoiceVolume;
                    break;
                case Type::Foot:
                    volume *= Settings::sound().mFootstepsVolume;
                    break;
                case Type::Music:
                    volume *= Settings::sound().mMusicVolume;
                    break;
                case Type::Movie:
                case Type::Mask:
                    break;
            }

            return volume;
        }

        std::unique_ptr<HeadCache> makeHeadCache(const VFS::Manager& vfs)
        {
            const std::size_t sizeMb = Settings::sound().mHeadCacheSize;
            if (sizeMb == 0)
                return nullptr;
            return std::make_unique<HeadCache>(vfs, sizeMb * 1024 * 1024);
        }

        // Match the playback path's resolution.
        VFS::Path::Normalized resolveSoundPath(std::string_view sound, const VFS::Manager& vfs)
        {
            return Misc::ResourceHelpers::correctSoundPath(
                Misc::ResourceHelpers::correctSoundPath(VFS::Path::toNormalized(sound)), vfs);
        }
    }

    // For combining PlayMode and Type flags
    inline int operator|(PlayMode a, Type b)
    {
        return static_cast<int>(a) | static_cast<int>(b);
    }

    SoundManager::SoundManager(const VFS::Manager* vfs, bool useSound,
        const std::filesystem::path& speechDirectory, const std::filesystem::path& userSpeechDirectory)
        : mVFS(vfs)
        , mHeadCache(makeHeadCache(*vfs))
        , mOutput(std::make_unique<OpenALOutput>(*this))
        , mWaterSoundUpdater(makeWaterSoundUpdaterSettings())
        , mSoundBuffers(*mOutput)
        , mMusicType(MWSound::MusicType::Normal)
        , mListenerUnderwater(false)
        , mListenerPos(0, 0, 0)
        , mListenerDir(1, 0, 0)
        , mListenerUp(0, 0, 1)
        , mListenerVel(0, 0, 0)
        , mUnderwaterSound(nullptr)
        , mNearWaterSound(nullptr)
        , mPlaybackPaused(false)
        , mTimePassed(0.f)
        , mLastCell(nullptr)
        , mCurrentRegionSound(nullptr)
    {
        mSpeechDirectory = speechDirectory;
        mUserSpeechDirectory = userSpeechDirectory;
        if (!useSound)
        {
            Log(Debug::Info) << "Sound disabled.";
            return;
        }

        if (!mOutput->init(Settings::sound().mDevice, Settings::sound().mHrtf, Settings::sound().mHrtfEnable))
        {
            Log(Debug::Error) << "Failed to initialize audio output, sound disabled";
            return;
        }

        std::vector<std::string> names = mOutput->enumerate();
        std::stringstream stream;

        stream << "Enumerated output devices:\n";
        for (const std::string& name : names)
            stream << "  " << name;

        Log(Debug::Info) << stream.str();
        stream.str("");

        names = mOutput->enumerateHrtf();
        if (!names.empty())
        {
            stream << "Enumerated HRTF names:\n";
            for (const std::string& name : names)
                stream << "  " << name;

            Log(Debug::Info) << stream.str();
        }

        if (mHeadCache != nullptr && Settings::sound().mWarmSounds)
        {
            mWarmQueue = std::make_unique<WarmQueue>(*vfs, *mHeadCache);
            // Music is independent of cell changes.
            constexpr VFS::Path::NormalizedView musicDir("music/");
            for (const VFS::Path::Normalized& name : vfs->getRecursiveDirectoryIterator(musicDir))
                if (hasAudioExtension(name))
                    mWarmQueue->enqueueStreamed(name);
        }
    }

    SoundManager::~SoundManager()
    {
        SoundManager::clear();
        mSoundBuffers.clear();
        mOutput.reset();
    }

    // Buffered decoders only read cached data.
    DecoderPtr SoundManager::getDecoder()
    {
        return std::make_shared<FFmpegDecoder>(mVFS, mHeadCache.get(), /*recordHead=*/false);
    }

    DecoderPtr SoundManager::getStreamDecoder()
    {
        return std::make_shared<FFmpegDecoder>(mVFS, mHeadCache.get(), /*recordHead=*/true);
    }

    DecoderPtr SoundManager::loadVoice(VFS::Path::NormalizedView voicefile)
    {
        try
        {
            DecoderPtr decoder = getStreamDecoder();
            decoder->open(Misc::ResourceHelpers::correctSoundPath(voicefile, *decoder->mResourceMgr));
            return decoder;
        }
        catch (std::exception& e)
        {
            Log(Debug::Error) << "Failed to load audio from " << voicefile << ": " << e.what();
        }

        return nullptr;
    }

    SoundPtr SoundManager::getSoundRef()
    {
        return mSounds.get();
    }

    StreamPtr SoundManager::getStreamRef()
    {
        return mStreams.get();
    }

    StreamPtr SoundManager::playVoice(DecoderPtr decoder, const osg::Vec3f& pos, bool playlocal)
    {
        MWBase::World* world = MWBase::Environment::get().getWorld();
        static const float fAudioMinDistanceMult
            = world->getStore().get<ESM::GameSetting>().find("fAudioMinDistanceMult")->mValue.getFloat();
        static const float fAudioMaxDistanceMult
            = world->getStore().get<ESM::GameSetting>().find("fAudioMaxDistanceMult")->mValue.getFloat();
        static const float fAudioVoiceDefaultMinDistance
            = world->getStore().get<ESM::GameSetting>().find("fAudioVoiceDefaultMinDistance")->mValue.getFloat();
        static const float fAudioVoiceDefaultMaxDistance
            = world->getStore().get<ESM::GameSetting>().find("fAudioVoiceDefaultMaxDistance")->mValue.getFloat();
        static float minDistance = std::max(fAudioVoiceDefaultMinDistance * fAudioMinDistanceMult, 1.0f);
        static float maxDistance = std::max(fAudioVoiceDefaultMaxDistance * fAudioMaxDistanceMult, minDistance);

        bool played;
        float basevol = volumeFromType(Type::Voice);
        StreamPtr sound = getStreamRef();
        if (playlocal)
        {
            sound->init([&] {
                SoundParams params;
                params.mBaseVolume = basevol;
                params.mFlags = PlayMode::NoEnv | Type::Voice | Play_2D;
                return params;
            }());
            played = mOutput->streamSound(std::move(decoder), sound.get(), true);
        }
        else
        {
            sound->init([&] {
                SoundParams params;
                params.mPos = pos;
                params.mBaseVolume = basevol;
                params.mMinDistance = minDistance;
                params.mMaxDistance = maxDistance;
                params.mFlags = PlayMode::Normal | Type::Voice | Play_3D;
                return params;
            }());
            played = mOutput->streamSound3D(std::move(decoder), sound.get(), true);
        }
        if (!played)
            return nullptr;
        return sound;
    }

    void SoundManager::stopMusic()
    {
        if (mMusic)
        {
            mOutput->finishStream(mMusic.get());
            mMusic = nullptr;
        }
    }

    void SoundManager::streamMusicFull(VFS::Path::NormalizedView filename)
    {
        if (!mOutput->isInitialized())
            return;

        stopMusic();
        if (filename.value().empty())
            return;

        Log(Debug::Info) << "Playing \"" << filename << "\"";

        DecoderPtr decoder = getStreamDecoder();
        try
        {
            decoder->open(filename);
        }
        catch (const std::exception& e)
        {
            Log(Debug::Error) << "Failed to load audio from \"" << filename << "\": " << e.what();
            return;
        }

        mMusic = getStreamRef();
        mMusic->init([&] {
            SoundParams params;
            params.mBaseVolume = volumeFromType(Type::Music);
            params.mFlags = PlayMode::NoEnvNoScaling | Type::Music | Play_2D;
            return params;
        }());
        mOutput->streamSound(std::move(decoder), mMusic.get());
    }

    void SoundManager::advanceMusic(VFS::Path::NormalizedView filename, float fadeOut)
    {
        if (!isMusicPlaying())
        {
            streamMusicFull(filename);
            return;
        }

        mNextMusic = filename;

        mMusic->setFadeout(fadeOut);
    }

    bool SoundManager::isMusicPlaying()
    {
        return mMusic && mOutput->isStreamPlaying(mMusic.get());
    }

    void SoundManager::streamMusic(VFS::Path::NormalizedView filename, MusicType type, float fade)
    {
        // Can not interrupt scripted music by built-in playlists
        if (mMusicType == MusicType::MWScript && type != MusicType::MWScript)
            return;

        mMusicType = type;
        advanceMusic(filename, fade);
    }

    namespace
    {
        struct Speaker
        {
            std::string_view mId;
            std::string_view mRace;
            bool mFemale = false;
        };

        Speaker describeSpeaker(const MWWorld::ConstPtr& actor)
        {
            Speaker speaker;
            if (actor.getType() == ESM::NPC::sRecordId)
            {
                const ESM::NPC& npc = *actor.get<ESM::NPC>()->mBase;
                speaker.mFemale = !npc.isMale();
                if (const ESM::StringRefId* const name = npc.mRace.getIf<ESM::StringRefId>())
                    speaker.mRace = name->getValue();
            }
            const ESM::RefId refId = actor.getCellRef().getRefId();
            if (const ESM::StringRefId* const name = refId.getIf<ESM::StringRefId>())
                speaker.mId = name->getValue();
            return speaker;
        }
    }

    namespace
    {
        /// Whom the races of mods sound like as long as nobody has chosen a voice for them.
        std::map<std::string, std::string, std::less<>> findRelatives(const MWWorld::ESMStore& store)
        {
            constexpr std::array<std::string_view, 10> known = { "argonian", "breton", "dark elf", "high elf",
                "imperial", "khajiit", "nord", "orc", "redguard", "wood elf" };
            const auto idOf = [](const ESM::RefId& id) {
                const ESM::StringRefId* const name = id.getIf<ESM::StringRefId>();
                return name == nullptr ? std::string() : Misc::StringUtils::lowerCase(name->getValue());
            };

            // How many of a kind have which name, and which kinds have somebody with a name.
            std::map<std::string, std::map<std::string, int>> names;
            std::map<std::string, std::set<std::string>> kinds;
            for (const ESM::NPC& npc : store.get<ESM::NPC>())
            {
                const std::string race = idOf(npc.mRace);
                if (race.empty())
                    continue;
                const std::string kind = race + (npc.isMale() ? " m" : " f");
                ++names[kind][npc.mName];
                kinds[npc.mName].insert(kind);
            }

            std::map<std::string, std::string, std::less<>> relatives;
            for (const ESM::Race& race : store.get<ESM::Race>())
            {
                const std::string id = idOf(race.mId), name = Misc::StringUtils::lowerCase(race.mName);
                if (id.empty() || std::find(known.begin(), known.end(), id) != known.end())
                    continue;
                // "Dark Elf", or "Malahk Orc"
                const auto same = std::find_if(known.begin(), known.end(), [&](std::string_view one) {
                    return name == one || name.ends_with(' ' + std::string(one));
                });
                for (const char* const sex : { " m", " f" })
                {
                    const std::string kind = id + sex;
                    if (same != known.end())
                    {
                        relatives[kind] = std::string(*same) + sex;
                        continue;
                    }
                    // Made for one person, who is also there with another race, at another age for instance.
                    int all = 0;
                    for (const auto& [person, count] : names[kind])
                        all += count;
                    for (const auto& [person, count] : names[kind])
                        if (!person.empty() && count * 2 > all)
                            for (const std::string& other : kinds[person])
                                if (other != kind && other.ends_with(sex))
                                    relatives.emplace(kind, other);
                }
            }
            return relatives;
        }
    }

    bool SoundManager::loadSpeech()
    {
        if (!std::exchange(mSpeechChecked, true) && Speech::isSupported(mSpeechDirectory))
        {
            mSpeech = std::make_unique<Speech>(mSpeechDirectory, mUserSpeechDirectory, *mVFS);
            auto relatives = findRelatives(MWBase::Environment::get().getWorld()->getStore());
            for (const auto& [kind, other] : relatives)
                Log(Debug::Verbose) << "Spoken dialogue: " << kind << " sounds like " << other;
            mSpeech->setRelatives(std::move(relatives));
        }
        return mSpeech != nullptr;
    }

    void SoundManager::say(const MWWorld::ConstPtr& ptr, VFS::Path::NormalizedView filename)
    {
        if (!mOutput->isInitialized() || isSpeechPreferred(ptr, filename))
            return;

        DecoderPtr decoder = loadVoice(filename);
        if (!decoder)
            return;

        onRecordedVoice(ptr);
        stopRemarks(ptr.mRef);
        startVoice(ptr, std::move(decoder));
    }

    namespace
    {
        const MWMechanics::CreatureStats& getStats(const MWWorld::ConstPtr& actor)
        {
            const MWWorld::Ptr ptr(
                const_cast<MWWorld::LiveCellRefBase*>(actor.mRef), const_cast<MWWorld::CellStore*>(actor.mCell));
            return ptr.getClass().getCreatureStats(ptr);
        }

        bool isFighting(const MWWorld::ConstPtr& ptr)
        {
            return ptr.getClass().isActor() && getStats(ptr).getAiSequence().isInCombat();
        }
    }

    void SoundManager::say(
        const MWWorld::ConstPtr& ptr, VFS::Path::NormalizedView filename, std::string_view text)
    {
        // Somebody in a crowd should not wait for all the others.
        constexpr std::size_t maxRemarks = 3;
        if (mOutput->isInitialized() && Settings::sound().mSpokenDialogue && Settings::sound().mSpeakRecordedLines
            && !ptr.isEmpty() && ptr != MWMechanics::getPlayer() && mRemarks.size() < maxRemarks
            && !isSpeechPreferred(ptr, filename) && !isOnlySounds(text) && !hasDrawnOutWord(text) && !isFighting(ptr)
            && loadSpeech())
        {
            const auto [id, race, female] = describeSpeaker(ptr);
            // Creatures mostly growl.
            if (ptr.getType() == ESM::NPC::sRecordId || mSpeech->hasOwnVoice(id, true))
            {
                Speech::Voice voice = mSpeech->findVoice(id, race, female);
                addMood(voice, ptr, text);
                if (auto line = mSpeech->speak(voice, text, false))
                {
                    stopSay(ptr);
                    SpokenDialogue& remark = mRemarks.emplace_back();
                    remark.mActor = ptr;
                    remark.mLine = std::move(line);
                    remark.mStart = std::chrono::steady_clock::now();
                    remark.mRecording = VFS::Path::Normalized(filename);
                    return;
                }
            }
        }
        say(ptr, filename);
    }

    bool SoundManager::isSpeechPreferred(const MWWorld::ConstPtr& ptr, VFS::Path::NormalizedView filename)
    {
        if (!Settings::sound().mSpokenDialogue || !Settings::sound().mSpeakRecordedLines)
            return false;
        for (SpokenDialogue& remark : mRemarks)
            if (!ptr.isEmpty() && remark.mActor == ptr)
                return true;
        if (mDialogue.mActor.isEmpty() || (!ptr.isEmpty() && ptr != mDialogue.mActor))
            return false;
        if (mDialogue.mLine != nullptr)
        {
            // Played after all if the line can't be made.
            mDialogue.mRecording = VFS::Path::Normalized(filename);
            return true;
        }
        if (mDialogue.mStream == nullptr)
            return false;
        for (const SaySoundMap* const sounds : { &mSaySoundsQueue, &mActiveSaySounds })
        {
            const auto found = sounds->find(mDialogue.mActor.mRef);
            if (found != sounds->end() && found->second.mStream.get() == mDialogue.mStream)
                return mOutput->isStreamPlaying(found->second.mStream.get());
        }
        return false;
    }

    void SoundManager::previewVoice(const SpeechVoice& voice, std::string_view text)
    {
        stopPreview();
        if (Speech* const speech = getSpeech())
        {
            SpeechVoice spoken = voice;
            addMood(spoken, {}, text);
            mPreview = speech->speak(spoken, text, true);
        }
    }

    void SoundManager::stopPreview()
    {
        if (mPreview != nullptr)
            Speech::cancel(*std::exchange(mPreview, nullptr));
        const Stream* const stream = std::exchange(mPreviewStream, nullptr);
        const auto found = mActiveSaySounds.find(nullptr);
        if (stream != nullptr && found != mActiveSaySounds.end() && found->second.mStream.get() == stream)
            stopSay(MWWorld::ConstPtr());
    }

    void SoundManager::updatePreview()
    {
        if (mPreview == nullptr || !Speech::isReady(*mPreview))
            return;
        const std::shared_ptr<Speech::Line> line = std::exchange(mPreview, nullptr);
        if (Speech::hasFailed(*line))
            return;
        stopSay(MWWorld::ConstPtr());
        if (StreamPtr sound = playVoice(Speech::makeDecoder(line), osg::Vec3f(), true))
        {
            Log(Debug::Verbose) << "Voice preview starts";
            mPreviewStream = sound.get();
            mActiveSaySounds.insert_or_assign(nullptr, SaySound{ nullptr, std::move(sound) });
        }
    }

    void SoundManager::addMood(SpeechVoice& voice, const MWWorld::ConstPtr& actor, std::string_view text) const
    {
        if (!Settings::sound().mEmotionalSpeech)
        {
            voice.mExact = true;
            voice.mMood.reset();
            return;
        }
        voice.mFeeling = Settings::sound().mSpeechExpressiveness;
        if (voice.mMood)
            return;
        MoodClues clues;
        if (!actor.isEmpty() && actor.getClass().isActor())
        {
            const MWMechanics::CreatureStats& stats = getStats(actor);
            clues.mHostile = stats.getAiSequence().isInCombat();
            clues.mHurt = stats.getHealth().getRatio() < 0.35f;
            if (actor.getClass().isNpc())
                clues.mDisposition = MWBase::Environment::get().getMechanicsManager()->getDerivedDisposition(
                    MWWorld::Ptr(const_cast<MWWorld::LiveCellRefBase*>(actor.mRef),
                        const_cast<MWWorld::CellStore*>(actor.mCell)));
        }
        voice.mMood = guessMood(text, clues);
    }

    void SoundManager::updateRemarks()
    {
        for (std::size_t i = 0; i < mRemarks.size();)
        {
            if (!Speech::isReady(*mRemarks[i].mLine))
            {
                ++i;
                continue;
            }
            const SpokenDialogue remark = std::move(mRemarks[i]);
            mRemarks.erase(mRemarks.begin() + i);
            if (Speech::hasFailed(*remark.mLine))
                say(remark.mActor, remark.mRecording);
            else
            {
                Log(Debug::Verbose) << "Spoken remark: starts after "
                                    << std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - remark.mStart)
                                           .count()
                                    << " ms";
                startVoice(remark.mActor, Speech::makeDecoder(remark.mLine));
            }
        }
    }

    void SoundManager::stopRemarks(const MWWorld::LiveCellRefBase* ref)
    {
        std::erase_if(mRemarks, [&](const SpokenDialogue& remark) {
            if (remark.mActor.mRef != ref)
                return false;
            Speech::cancel(*remark.mLine);
            return true;
        });
    }

    void SoundManager::startVoice(const MWWorld::ConstPtr& ptr, DecoderPtr decoder)
    {
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const osg::Vec3f pos = world->getActorHeadTransform(ptr).getTrans();

        stopSay(ptr);
        StreamPtr sound = playVoice(std::move(decoder), pos, (ptr == MWMechanics::getPlayer()));
        if (!sound)
            return;

        mSaySoundsQueue.emplace(ptr.mRef, SaySound{ ptr.mCell, std::move(sound) });
    }

    void SoundManager::speakDialogue(const MWWorld::Ptr& actor, std::string_view text)
    {
        if (!actor.isEmpty())
        {
            const auto [id, race, female] = describeSpeaker(actor);
            mLastSpeaker = { std::string(id), std::string(actor.getClass().getName(actor)),
                race.empty() ? std::string() : std::string(race) + (female ? " f" : " m"), female };
        }
        if (!mOutput->isInitialized() || !Settings::sound().mSpokenDialogue || actor.isEmpty() || !loadSpeech())
            return;

        // Some answers come in several parts at once.
        std::string all;
        if (mDialogue.mLine != nullptr && mDialogue.mFrames == 0 && mDialogue.mActor == actor)
            all = mDialogue.mText + "\n";
        all += text;

        stopDialogue();
        stopRemarks(actor.mRef);

        const auto [id, race, female] = describeSpeaker(actor);
        // Made at once, so that it is there when it is clear that nothing else speaks.
        Speech::Voice voice = mSpeech->findVoice(id, race, female);
        addMood(voice, actor, all);
        if (!isOnlySounds(all))
            mDialogue.mLine = mSpeech->speak(voice, all, true);
        mDialogue.mActor = actor;
        mDialogue.mText = std::move(all);
        mDialogue.mStart = std::chrono::steady_clock::now();
    }

    void SoundManager::stopDialogue()
    {
        const SpokenDialogue dialogue = std::exchange(mDialogue, {});
        if (dialogue.mLine != nullptr)
            Speech::cancel(*dialogue.mLine);
        if (dialogue.mStream == nullptr)
            return;
        for (const SaySoundMap* const sounds : { &mSaySoundsQueue, &mActiveSaySounds })
        {
            const auto found = sounds->find(dialogue.mActor.mRef);
            if (found != sounds->end() && found->second.mStream.get() == dialogue.mStream)
            {
                stopSay(dialogue.mActor);
                return;
            }
        }
    }

    void SoundManager::onRecordedVoice(const MWWorld::ConstPtr& ptr)
    {
        if (mDialogue.mActor.isEmpty() || (!ptr.isEmpty() && ptr != mDialogue.mActor))
            return;
        Log(Debug::Verbose) << "Spoken dialogue: gives way to a recording";
        stopDialogue();
    }

    void SoundManager::updateDialogue()
    {
        if (mDialogue.mLine == nullptr)
            return;
        // Mods that play recordings hear of the answer through Lua, which takes them a few frames.
        constexpr int patienceFrames = 6;
        constexpr std::chrono::milliseconds patience(150);
        if (++mDialogue.mFrames < patienceFrames || std::chrono::steady_clock::now() - mDialogue.mStart < patience
            || !Speech::isReady(*mDialogue.mLine))
            return;

        const std::shared_ptr<Speech::Line> line = std::exchange(mDialogue.mLine, nullptr);
        if (Speech::hasFailed(*line))
        {
            if (!mDialogue.mRecording.empty())
                say(mDialogue.mActor, mDialogue.mRecording);
            return;
        }
        // Also ends what was said before the answer.
        stopSay(MWWorld::ConstPtr());
        startVoice(mDialogue.mActor, Speech::makeDecoder(line));
        const auto started = mSaySoundsQueue.find(mDialogue.mActor.mRef);
        if (started != mSaySoundsQueue.end())
            mDialogue.mStream = started->second.mStream.get();
        Log(Debug::Verbose) << "Spoken dialogue: " << (mDialogue.mStream != nullptr ? "starts" : "could not start")
                            << " after "
                            << std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - mDialogue.mStart)
                                   .count()
                            << " ms";
    }

    float SoundManager::getSaySoundLoudness(const MWWorld::ConstPtr& ptr) const
    {
        SaySoundMap::const_iterator snditer = mActiveSaySounds.find(ptr.mRef);
        if (snditer != mActiveSaySounds.end())
        {
            Stream* sound = snditer->second.mStream.get();
            return mOutput->getStreamLoudness(sound);
        }

        return 0.0f;
    }

    void SoundManager::say(VFS::Path::NormalizedView filename)
    {
        if (!mOutput->isInitialized())
            return;

        DecoderPtr decoder = loadVoice(filename);
        if (!decoder)
            return;

        if (isSpeechPreferred(MWWorld::ConstPtr(), filename))
            return;
        onRecordedVoice(MWWorld::ConstPtr());
        stopSay(MWWorld::ConstPtr());
        StreamPtr sound = playVoice(std::move(decoder), osg::Vec3f(), true);
        if (!sound)
            return;

        mActiveSaySounds.emplace(nullptr, SaySound{ nullptr, std::move(sound) });
    }

    bool SoundManager::sayDone(const MWWorld::ConstPtr& ptr) const
    {
        if (std::ranges::any_of(mRemarks, [&](const SpokenDialogue& remark) { return remark.mActor.mRef == ptr.mRef; }))
            return false;
        SaySoundMap::const_iterator snditer = mActiveSaySounds.find(ptr.mRef);
        if (snditer != mActiveSaySounds.end())
        {
            if (mOutput->isStreamPlaying(snditer->second.mStream.get()))
                return false;
            return true;
        }
        return true;
    }

    bool SoundManager::sayActive(const MWWorld::ConstPtr& ptr) const
    {
        if (std::ranges::any_of(mRemarks, [&](const SpokenDialogue& remark) { return remark.mActor.mRef == ptr.mRef; }))
            return true;
        SaySoundMap::const_iterator snditer = mSaySoundsQueue.find(ptr.mRef);
        if (snditer != mSaySoundsQueue.end())
        {
            if (mOutput->isStreamPlaying(snditer->second.mStream.get()))
                return true;
            return false;
        }

        snditer = mActiveSaySounds.find(ptr.mRef);
        if (snditer != mActiveSaySounds.end())
        {
            if (mOutput->isStreamPlaying(snditer->second.mStream.get()))
                return true;
            return false;
        }

        return false;
    }

    void SoundManager::stopSay(const MWWorld::ConstPtr& ptr)
    {
        SaySoundMap::iterator snditer = mSaySoundsQueue.find(ptr.mRef);
        if (snditer != mSaySoundsQueue.end())
        {
            mOutput->finishStream(snditer->second.mStream.get());
            mSaySoundsQueue.erase(snditer);
        }

        snditer = mActiveSaySounds.find(ptr.mRef);
        if (snditer != mActiveSaySounds.end())
        {
            mOutput->finishStream(snditer->second.mStream.get());
            mActiveSaySounds.erase(snditer);
        }
    }

    Stream* SoundManager::playTrack(const DecoderPtr& decoder, Type type)
    {
        if (!mOutput->isInitialized())
            return nullptr;

        StreamPtr track = getStreamRef();
        track->init([&] {
            SoundParams params;
            params.mBaseVolume = volumeFromType(type);
            params.mFlags = PlayMode::NoEnvNoScaling | type | Play_2D;
            return params;
        }());
        if (!mOutput->streamSound(decoder, track.get()))
            return nullptr;

        Stream* result = track.get();
        const auto it = std::lower_bound(mActiveTracks.begin(), mActiveTracks.end(), track);
        mActiveTracks.insert(it, std::move(track));
        return result;
    }

    void SoundManager::stopTrack(Stream* stream)
    {
        mOutput->finishStream(stream);
        TrackList::iterator iter = std::lower_bound(mActiveTracks.begin(), mActiveTracks.end(), stream,
            [](const StreamPtr& lhs, Stream* rhs) { return lhs.get() < rhs; });
        if (iter != mActiveTracks.end() && iter->get() == stream)
            mActiveTracks.erase(iter);
    }

    double SoundManager::getTrackTimeDelay(Stream* stream)
    {
        return mOutput->getStreamDelay(stream);
    }

    bool SoundManager::remove3DSoundAtDistance(PlayMode mode, const MWWorld::ConstPtr& ptr) const
    {
        if (!mOutput->isInitialized())
            return true;

        const osg::Vec3f objpos(ptr.getRefData().getPosition().asVec3());
        const float squaredDist = (mListenerPos - objpos).length2();
        if ((mode & PlayMode::RemoveAtDistance) && squaredDist > sSoundCullDistance * sSoundCullDistance)
            return true;

        return false;
    }

    Sound* SoundManager::playSound(SoundBuffer* sfx, float volume, float pitch, Type type, PlayMode mode, float offset)
    {
        if (!mOutput->isInitialized())
            return nullptr;

        // Only one copy of given sound can be played at time, so stop previous copy
        stopSound(sfx, MWWorld::ConstPtr());

        SoundPtr sound = getSoundRef();
        sound->init([&] {
            SoundParams params;
            params.mVolume = volume * sfx->getVolume();
            params.mBaseVolume = volumeFromType(type);
            params.mPitch = pitch;
            params.mFlags = mode | type | Play_2D;
            return params;
        }());
        if (!mOutput->playSound(sound.get(), sfx->getHandle(), offset))
            return nullptr;

        Sound* result = sound.get();
        mActiveSounds[nullptr].mList.emplace_back(std::move(sound), sfx);
        mSoundBuffers.use(*sfx);
        return result;
    }

    Sound* SoundManager::playSound(
        VFS::Path::NormalizedView fileName, float volume, float pitch, Type type, PlayMode mode, float offset)
    {
        if (!mOutput->isInitialized())
            return nullptr;

        if (!mVFS->exists(fileName))
            return nullptr;

        SoundBuffer* const sfx = mSoundBuffers.load(fileName);
        if (!sfx)
            return nullptr;

        return playSound(sfx, volume, pitch, type, mode, offset);
    }

    Sound* SoundManager::playSound(
        const ESM::RefId& soundId, float volume, float pitch, Type type, PlayMode mode, float offset)
    {
        if (!mOutput->isInitialized())
            return nullptr;

        SoundBuffer* sfx = mSoundBuffers.load(soundId);
        if (!sfx)
            return nullptr;

        return playSound(sfx, volume, pitch, type, mode, offset);
    }

    Sound* SoundManager::playSound3D(const MWWorld::ConstPtr& ptr, SoundBuffer* sfx, float volume, float pitch,
        Type type, PlayMode mode, float offset)
    {
        if (!mOutput->isInitialized())
            return nullptr;

        // Only one copy of given sound can be played at time on ptr, so stop previous copy
        stopSound(sfx, ptr);

        const osg::Vec3f objpos(ptr.getRefData().getPosition().asVec3());
        const float squaredDist = (mListenerPos - objpos).length2();

        bool played;
        SoundPtr sound = getSoundRef();
        if (!(mode & PlayMode::NoPlayerLocal) && ptr == MWMechanics::getPlayer())
        {
            sound->init([&] {
                SoundParams params;
                params.mVolume = volume * sfx->getVolume();
                params.mBaseVolume = volumeFromType(type);
                params.mPitch = pitch;
                params.mFlags = mode | type | Play_2D;
                return params;
            }());
            played = mOutput->playSound(sound.get(), sfx->getHandle(), offset);
        }
        else
        {
            sound->init([&] {
                SoundParams params;
                params.mPos = objpos;
                params.mVolume = volume * sfx->getVolume();
                params.mBaseVolume = volumeFromType(type);
                params.mFadeVolume = initialFadeVolume(squaredDist, sfx, type, mode);
                params.mPitch = pitch;
                params.mMinDistance = sfx->getMinDist();
                params.mMaxDistance = sfx->getMaxDist();
                params.mFlags = mode | type | Play_3D;
                return params;
            }());
            played = mOutput->playSound3D(sound.get(), sfx->getHandle(), offset);
        }
        if (!played)
            return nullptr;

        Sound* result = sound.get();
        auto it = mActiveSounds.find(ptr.mRef);
        if (it == mActiveSounds.end())
            it = mActiveSounds.emplace(ptr.mRef, ActiveSound{ ptr.mCell, {} }).first;
        it->second.mList.emplace_back(std::move(sound), sfx);
        mSoundBuffers.use(*sfx);
        return result;
    }

    Sound* SoundManager::playSound3D(const MWWorld::ConstPtr& ptr, const ESM::RefId& soundId, float volume, float pitch,
        Type type, PlayMode mode, float offset)
    {
        if (remove3DSoundAtDistance(mode, ptr))
            return nullptr;

        // Look up the sound in the ESM data
        SoundBuffer* sfx = mSoundBuffers.load(soundId);
        if (!sfx)
            return nullptr;

        return playSound3D(ptr, sfx, volume, pitch, type, mode, offset);
    }

    Sound* SoundManager::playSound3D(const MWWorld::ConstPtr& ptr, VFS::Path::NormalizedView fileName, float volume,
        float pitch, Type type, PlayMode mode, float offset)
    {
        if (remove3DSoundAtDistance(mode, ptr))
            return nullptr;

        // Look up the sound
        if (!mVFS->exists(fileName))
            return nullptr;

        SoundBuffer* const sfx = mSoundBuffers.load(fileName);
        if (!sfx)
            return nullptr;

        return playSound3D(ptr, sfx, volume, pitch, type, mode, offset);
    }

    Sound* SoundManager::playSound3D(const osg::Vec3f& initialPos, const ESM::RefId& soundId, float volume, float pitch,
        Type type, PlayMode mode, float offset)
    {
        if (!mOutput->isInitialized())
            return nullptr;

        // Look up the sound in the ESM data
        SoundBuffer* sfx = mSoundBuffers.load(soundId);
        if (!sfx)
            return nullptr;

        const float squaredDist = (mListenerPos - initialPos).length2();

        SoundPtr sound = getSoundRef();
        sound->init([&] {
            SoundParams params;
            params.mPos = initialPos;
            params.mVolume = volume * sfx->getVolume();
            params.mBaseVolume = volumeFromType(type);
            params.mFadeVolume = initialFadeVolume(squaredDist, sfx, type, mode);
            params.mPitch = pitch;
            params.mMinDistance = sfx->getMinDist();
            params.mMaxDistance = sfx->getMaxDist();
            params.mFlags = mode | type | Play_3D;
            return params;
        }());
        if (!mOutput->playSound3D(sound.get(), sfx->getHandle(), offset))
            return nullptr;

        Sound* result = sound.get();
        mActiveSounds[nullptr].mList.emplace_back(std::move(sound), sfx);
        mSoundBuffers.use(*sfx);
        return result;
    }

    void SoundManager::stopSound(Sound* sound)
    {
        if (sound)
            mOutput->finishSound(sound);
    }

    void SoundManager::stopSound(SoundBuffer* sfx, const MWWorld::ConstPtr& ptr)
    {
        SoundMap::iterator snditer = mActiveSounds.find(ptr.mRef);
        if (snditer != mActiveSounds.end())
        {
            for (SoundBufferRefPair& snd : snditer->second.mList)
            {
                if (snd.second == sfx)
                    mOutput->finishSound(snd.first.get());
            }
        }
    }

    void SoundManager::stopSound3D(const MWWorld::ConstPtr& ptr, const ESM::RefId& soundId)
    {
        if (!mOutput->isInitialized())
            return;

        SoundBuffer* sfx = mSoundBuffers.lookup(soundId);
        if (!sfx)
            return;

        stopSound(sfx, ptr);
    }

    void SoundManager::stopSound3D(const MWWorld::ConstPtr& ptr, VFS::Path::NormalizedView fileName)
    {
        if (!mOutput->isInitialized())
            return;

        SoundBuffer* const sfx = mSoundBuffers.lookup(fileName);
        if (!sfx)
            return;

        stopSound(sfx, ptr);
    }

    void SoundManager::stopSound3D(const MWWorld::ConstPtr& ptr)
    {
        SoundMap::iterator snditer = mActiveSounds.find(ptr.mRef);
        if (snditer != mActiveSounds.end())
        {
            for (SoundBufferRefPair& snd : snditer->second.mList)
                mOutput->finishSound(snd.first.get());
        }
        stopRemarks(ptr.mRef);
        SaySoundMap::iterator sayiter = mSaySoundsQueue.find(ptr.mRef);
        if (sayiter != mSaySoundsQueue.end())
            mOutput->finishStream(sayiter->second.mStream.get());
        sayiter = mActiveSaySounds.find(ptr.mRef);
        if (sayiter != mActiveSaySounds.end())
            mOutput->finishStream(sayiter->second.mStream.get());
    }

    void SoundManager::stopSound(const MWWorld::CellStore* cell)
    {
        if (!mDialogue.mActor.isEmpty() && mDialogue.mActor.mCell == cell)
            stopDialogue();
        std::erase_if(mRemarks, [&](const SpokenDialogue& remark) {
            if (remark.mActor.mCell != cell)
                return false;
            Speech::cancel(*remark.mLine);
            return true;
        });

        for (auto& [ref, sound] : mActiveSounds)
        {
            if (ref != nullptr && ref != MWMechanics::getPlayer().mRef && sound.mCell == cell)
            {
                for (SoundBufferRefPair& sndbuf : sound.mList)
                    mOutput->finishSound(sndbuf.first.get());
            }
        }

        for (const auto& [ref, sound] : mSaySoundsQueue)
        {
            if (ref != nullptr && ref != MWMechanics::getPlayer().mRef && sound.mCell == cell)
                mOutput->finishStream(sound.mStream.get());
        }

        for (const auto& [ref, sound] : mActiveSaySounds)
        {
            if (ref != nullptr && ref != MWMechanics::getPlayer().mRef && sound.mCell == cell)
                mOutput->finishStream(sound.mStream.get());
        }
    }

    void SoundManager::fadeOutSound3D(const MWWorld::ConstPtr& ptr, const ESM::RefId& soundId, float duration)
    {
        SoundMap::iterator snditer = mActiveSounds.find(ptr.mRef);
        if (snditer != mActiveSounds.end())
        {
            SoundBuffer* sfx = mSoundBuffers.lookup(soundId);
            if (sfx == nullptr)
                return;
            for (SoundBufferRefPair& sndbuf : snditer->second.mList)
            {
                if (sndbuf.second == sfx)
                    sndbuf.first->setFadeout(duration);
            }
        }
    }

    bool SoundManager::getSoundPlaying(const MWWorld::ConstPtr& ptr, VFS::Path::NormalizedView fileName) const
    {
        SoundMap::const_iterator snditer = mActiveSounds.find(ptr.mRef);
        if (snditer != mActiveSounds.end())
        {
            SoundBuffer* const sfx = mSoundBuffers.lookup(fileName);
            if (!sfx)
                return false;

            return std::find_if(snditer->second.mList.cbegin(), snditer->second.mList.cend(),
                       [this, sfx](const SoundBufferRefPair& snd) -> bool {
                           return snd.second == sfx && mOutput->isSoundPlaying(snd.first.get());
                       })
                != snditer->second.mList.cend();
        }
        return false;
    }

    bool SoundManager::getSoundPlaying(const MWWorld::ConstPtr& ptr, const ESM::RefId& soundId) const
    {
        SoundMap::const_iterator snditer = mActiveSounds.find(ptr.mRef);
        if (snditer != mActiveSounds.end())
        {
            SoundBuffer* sfx = mSoundBuffers.lookup(soundId);
            if (!sfx)
                return false;

            return std::find_if(snditer->second.mList.cbegin(), snditer->second.mList.cend(),
                       [this, sfx](const SoundBufferRefPair& snd) -> bool {
                           return snd.second == sfx && mOutput->isSoundPlaying(snd.first.get());
                       })
                != snditer->second.mList.cend();
        }
        return false;
    }

    void SoundManager::pauseSounds(BlockerType blocker, int types)
    {
        if (mOutput->isInitialized())
        {
            if (mPausedSoundTypes[blocker] != 0)
                resumeSounds(blocker);

            types = types & Type::Mask;
            mOutput->pauseSounds(types);
            mPausedSoundTypes[blocker] = types;
        }
    }

    void SoundManager::resumeSounds(BlockerType blocker)
    {
        if (mOutput->isInitialized())
        {
            mPausedSoundTypes[blocker] = 0;
            int types = int(Type::Mask);
            for (int currentBlocker = 0; currentBlocker < BlockerType::MaxCount; currentBlocker++)
            {
                if (currentBlocker != blocker)
                    types &= ~mPausedSoundTypes[currentBlocker];
            }

            mOutput->resumeSounds(types);
        }
    }

    void SoundManager::pausePlayback()
    {
        if (mPlaybackPaused)
            return;

        mPlaybackPaused = true;
        mOutput->pauseActiveDevice();
    }

    void SoundManager::resumePlayback()
    {
        if (!mPlaybackPaused)
            return;

        mPlaybackPaused = false;
        mOutput->resumeActiveDevice();
    }

    void SoundManager::warmStoreSounds()
    {
        if (mWarmQueue == nullptr)
            return;

        const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();

        // Cover non-cell and scripted sounds.
        for (const ESM::Sound& sound : store.get<ESM::Sound>())
            mWarmQueue->enqueue(resolveSoundPath(sound.mSound, *mVFS));

        // Voice topics can play during gameplay.
        for (const ESM::Dialogue& topic : store.get<ESM::Dialogue>())
        {
            if (topic.mType != ESM::Dialogue::Voice)
                continue;
            for (const ESM::DialInfo& info : topic.mInfo)
                if (!info.mSound.empty())
                    mWarmQueue->enqueueStreamed(resolveSoundPath(info.mSound, *mVFS));
        }
    }

    void SoundManager::warmCellSounds()
    {
        if (mWarmQueue == nullptr)
            return;
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::Cell* cell = world->getPlayerPtr().getCell()->getCell();
        if (cell == mLastWarmedCell)
            return;
        mLastWarmedCell = cell;

        const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();

        // Soundgen keys resolve through matching models.
        std::set<VFS::Path::NormalizedView> soundGenModels;
        std::unordered_map<const SceneUtil::TextKeyMap*, decltype(soundGenModels)::iterator> soundGenSources;
        std::vector<const SceneUtil::TextKeyMap*> keyMaps;
        for (MWWorld::CellStore* cellStore : world->getActiveCells())
        {
            if (const ESM::Region* region = store.get<ESM::Region>().search(cellStore->getCell()->getRegion()))
                for (const ESM::Region::SoundRef& sound : region->mSoundList)
                    enqueueWarmSound(sound.mSound);

            cellStore->forEachConst([&](const MWWorld::ConstPtr& ptr) {
                const ESM::RefId sound = ptr.getClass().getSound(ptr);
                if (!sound.empty())
                    enqueueWarmSound(sound);
                // Any animated object can dispatch keys.
                if (const MWRender::Animation* anim = world->getAnimation(ptr))
                {
                    constexpr std::string_view soundPrefix = "sound: ";
                    constexpr std::string_view soundGenPrefix = "soundgen: ";
                    keyMaps.clear();
                    anim->getTextKeyMaps(keyMaps);
                    for (const SceneUtil::TextKeyMap* keys : keyMaps)
                    {
                        const auto [it, inserted] = soundGenSources.try_emplace(keys, soundGenModels.end());
                        if (inserted)
                        {
                            bool hasSoundGen = false;
                            for (const auto& [time, key] : *keys)
                            {
                                if (key.starts_with(soundPrefix))
                                    enqueueWarmSound(
                                        ESM::RefId::stringRefId(std::string_view(key).substr(soundPrefix.size())));
                                else if (key.starts_with(soundGenPrefix))
                                    hasSoundGen = true;
                            }
                            if (hasSoundGen)
                                it->second = soundGenModels.insert(ptr.getClass().getModel(ptr)).first;
                        }
                        else if (it->second != soundGenModels.end())
                        {
                            const VFS::Path::NormalizedView model = ptr.getClass().getModel(ptr);
                            if (model != *it->second)
                                it->second = soundGenModels.insert(model).first;
                        }
                    }
                }
                return true;
            });
        }
        if (soundGenModels.empty())
            return;
        std::set<ESM::RefId> creatures;
        for (const ESM::Creature& creature : store.get<ESM::Creature>())
            if (soundGenModels.count(creature.mModel.getNormalized()) > 0)
                creatures.insert(creature.mOriginal.empty() ? creature.mId : creature.mOriginal);
        for (const ESM::SoundGenerator& soundGen : store.get<ESM::SoundGenerator>())
            if (soundGen.mCreature.empty() || creatures.count(soundGen.mCreature) > 0)
                enqueueWarmSound(soundGen.mSound);
    }

    void SoundManager::enqueueWarmSound(const ESM::RefId& soundId)
    {
        const ESM::Sound* sound = MWBase::Environment::get().getESMStore()->get<ESM::Sound>().search(soundId);
        if (sound != nullptr)
            mWarmQueue->enqueue(resolveSoundPath(sound->mSound, *mVFS), true);
    }

    void SoundManager::updateRegionSound(float duration)
    {
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::ConstPtr player = world->getPlayerPtr();
        auto cell = player.getCell()->getCell();

        if (!cell->isExterior() && !cell->isQuasiExterior())
            return;
        if (mCurrentRegionSound && mOutput->isSoundPlaying(mCurrentRegionSound))
            return;

        ESM::RefId next = mRegionSoundSelector.getNextRandom(duration, cell->getRegion());
        if (!next.empty())
            mCurrentRegionSound = playSound(next, 1.0f, 1.0f);
    }

    void SoundManager::updateWaterSound()
    {
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const MWWorld::ConstPtr player = world->getPlayerPtr();

        const MWWorld::Cell* curcell = player.getCell()->getCell();
        const auto update = mWaterSoundUpdater.update(player, *world);

        WaterSoundAction action;
        SoundBuffer* sfx;
        std::tie(action, sfx) = getWaterSoundAction(update, curcell);

        switch (action)
        {
            case WaterSoundAction::DoNothing:
                break;
            case WaterSoundAction::SetVolume:
                mNearWaterSound->setVolume(update.mVolume * sfx->getVolume());
                mNearWaterSound->setFade(sSfxFadeInDuration, 1.0f, Play_FadeExponential);
                break;
            case WaterSoundAction::FinishSound:
                mNearWaterSound->setFade(sSfxFadeOutDuration, 0.0f, Play_FadeExponential | Play_StopAtFadeEnd);
                break;
            case WaterSoundAction::PlaySound:
                if (mNearWaterSound)
                    mOutput->finishSound(mNearWaterSound);
                mNearWaterSound = playSound(update.mId, update.mVolume, 1.0f, Type::Sfx, PlayMode::Loop);
                break;
        }

        mLastCell = curcell;
    }

    std::pair<SoundManager::WaterSoundAction, SoundBuffer*> SoundManager::getWaterSoundAction(
        const WaterSoundUpdate& update, const MWWorld::Cell* cell) const
    {
        if (mNearWaterSound)
        {
            if (update.mVolume == 0.0f)
                return { WaterSoundAction::FinishSound, nullptr };

            bool soundIdChanged = false;

            SoundBuffer* sfx = mSoundBuffers.lookup(update.mId);
            if (mLastCell != cell)
            {
                const auto snditer = mActiveSounds.find(nullptr);
                if (snditer != mActiveSounds.end())
                {
                    const auto pairiter = std::find_if(snditer->second.mList.begin(), snditer->second.mList.end(),
                        [this](const SoundBufferRefPairList::value_type& item) -> bool {
                            return mNearWaterSound == item.first.get();
                        });
                    if (pairiter != snditer->second.mList.end() && pairiter->second != sfx)
                        soundIdChanged = true;
                }
            }

            if (soundIdChanged)
                return { WaterSoundAction::PlaySound, nullptr };

            if (sfx)
                return { WaterSoundAction::SetVolume, sfx };
        }
        else if (update.mVolume > 0.0f)
            return { WaterSoundAction::PlaySound, nullptr };

        return { WaterSoundAction::DoNothing, nullptr };
    }

    void SoundManager::cull3DSound(SoundBase* sound)
    {
        // Hard-coded distance is from an original engine
        const float maxDist = sound->getDistanceCull() ? sSoundCullDistance : sound->getMaxDistance();
        const float squaredMaxDist = maxDist * maxDist;

        const osg::Vec3f pos = sound->getPosition();
        const float squaredDist = (mListenerPos - pos).length2();

        if (squaredDist > squaredMaxDist)
        {
            // If getDistanceCull() is set, delete the sound after it has faded out
            sound->setFade(
                sSfxFadeOutDuration, 0.0f, Play_FadeExponential | (sound->getDistanceCull() ? Play_StopAtFadeEnd : 0));
        }
        else
        {
            // Fade sounds back in once they are in range
            sound->setFade(sSfxFadeInDuration, 1.0f, Play_FadeExponential);
        }
    }

    void SoundManager::updateSounds(float duration)
    {
        updateDialogue();
        updateRemarks();
        updatePreview();

        // We update active say sounds map for specific actors here
        // because for vanilla compatibility we can't do it immediately.
        SaySoundMap::iterator queuesayiter = mSaySoundsQueue.begin();
        while (queuesayiter != mSaySoundsQueue.end())
        {
            const auto dst = mActiveSaySounds.find(queuesayiter->first);
            if (dst == mActiveSaySounds.end())
                mActiveSaySounds.emplace(queuesayiter->first, std::move(queuesayiter->second));
            else
                dst->second = std::move(queuesayiter->second);
            mSaySoundsQueue.erase(queuesayiter++);
        }

        mSoundBuffers.grow(mOutput->updateLoading());

        mTimePassed += duration;
        if (mTimePassed < sMinUpdateInterval)
            return;
        duration = mTimePassed;
        mTimePassed = 0.0f;

        Environment env = Env_Normal;
        if (mListenerUnderwater)
            env = Env_Underwater;
        else if (mUnderwaterSound)
        {
            mOutput->finishSound(mUnderwaterSound);
            mUnderwaterSound = nullptr;
        }

        mOutput->startUpdate();
        mOutput->updateListener(mListenerPos, mListenerDir, mListenerUp, mListenerVel, env, mListenerRoom);

        updateMusic(duration);

        // Check if any sounds are finished playing, and trash them
        SoundMap::iterator snditer = mActiveSounds.begin();
        while (snditer != mActiveSounds.end())
        {
            MWWorld::ConstPtr ptr = snditer->first;
            SoundBufferRefPairList::iterator sndidx = snditer->second.mList.begin();
            while (sndidx != snditer->second.mList.end())
            {
                Sound* sound = sndidx->first.get();

                if (sound->getIs3D())
                {
                    if (!ptr.isEmpty())
                    {
                        sound->setLastPosition(sound->getPosition());
                        sound->setPosition(ptr.getRefData().getPosition().asVec3());
                        MWBase::World* world = MWBase::Environment::get().getWorld();
                        sound->setVelocity(
                            (sound->getPosition() - sound->getLastPosition()) / world->getPhysicsFrameRateDt());
                    }

                    cull3DSound(sound);
                }

                if (!sound->updateFade(duration) || !mOutput->isSoundPlaying(sound))
                {
                    mOutput->finishSound(sound);
                    if (sound == mUnderwaterSound)
                        mUnderwaterSound = nullptr;
                    if (sound == mNearWaterSound)
                        mNearWaterSound = nullptr;
                    mSoundBuffers.release(*sndidx->second);
                    sndidx = snditer->second.mList.erase(sndidx);
                }
                else
                {
                    mOutput->updateSound(sound);
                    ++sndidx;
                }
            }
            if (snditer->second.mList.empty())
                snditer = mActiveSounds.erase(snditer);
            else
                ++snditer;
        }

        SaySoundMap::iterator sayiter = mActiveSaySounds.begin();
        while (sayiter != mActiveSaySounds.end())
        {
            MWWorld::ConstPtr ptr = sayiter->first;
            Stream* sound = sayiter->second.mStream.get();
            if (sound->getIs3D())
            {
                if (!ptr.isEmpty())
                {
                    sound->setLastPosition(sound->getPosition());
                    MWBase::World* world = MWBase::Environment::get().getWorld();
                    sound->setPosition(world->getActorHeadTransform(ptr).getTrans());
                    sound->setVelocity(
                        (sound->getPosition() - sound->getLastPosition()) / world->getPhysicsFrameRateDt());
                }

                cull3DSound(sound);
            }

            if (!sound->updateFade(duration) || !mOutput->isStreamPlaying(sound))
            {
                mOutput->finishStream(sound);
                sayiter = mActiveSaySounds.erase(sayiter);
            }
            else
            {
                mOutput->updateStream(sound);
                ++sayiter;
            }
        }

        TrackList::iterator trkiter = mActiveTracks.begin();
        while (trkiter != mActiveTracks.end())
        {
            Stream* sound = trkiter->get();
            if (!mOutput->isStreamPlaying(sound))
            {
                mOutput->finishStream(sound);
                trkiter = mActiveTracks.erase(trkiter);
            }
            else
            {
                sound->updateFade(duration);

                mOutput->updateStream(sound);
                ++trkiter;
            }
        }

        if (mListenerUnderwater)
        {
            // Play underwater sound (after updating sounds)
            if (!mUnderwaterSound)
                mUnderwaterSound
                    = playSound(ESM::RefId::stringRefId("Underwater"), 1.0f, 1.0f, Type::Sfx, PlayMode::LoopNoEnv);
        }
        mOutput->finishUpdate();
    }

    void SoundManager::updateMusic(float duration)
    {
        if (!mMusic || !mMusic->updateFade(duration) || !mOutput->isStreamPlaying(mMusic.get()))
        {
            stopMusic();
            if (!mNextMusic.value().empty())
            {
                streamMusicFull(mNextMusic);
                mNextMusic = VFS::Path::Normalized();
            }
            else
                mMusicType = MusicType::Normal;
        }
        else
        {
            mOutput->updateStream(mMusic.get());
        }
    }

    void SoundManager::update(float duration)
    {
        if (!mOutput->isInitialized() || mPlaybackPaused)
            return;

        MWBase::StateManager::State state = MWBase::Environment::get().getStateManager()->getState();
        bool isMainMenu = MWBase::Environment::get().getWindowManager()->containsMode(MWGui::GM_MainMenu)
            && state == MWBase::StateManager::State_NoGame;

        if (isMainMenu && !isMusicPlaying())
        {
            if (mVFS->exists(MWSound::titleMusic))
                streamMusic(MWSound::titleMusic, MWSound::MusicType::Normal);
        }

        updateSounds(duration);
        if (state != MWBase::StateManager::State_NoGame)
        {
            warmCellSounds();
            updateRegionSound(duration);
            updateWaterSound();
        }
    }

    void SoundManager::processChangedSettings(const Settings::CategorySettingVector& settings)
    {
        if (!mOutput->isInitialized())
            return;
        mOutput->startUpdate();
        for (SoundMap::value_type& snd : mActiveSounds)
        {
            for (SoundBufferRefPair& sndbuf : snd.second.mList)
            {
                Sound* sound = sndbuf.first.get();
                sound->setBaseVolume(volumeFromType(sound->getPlayType()));
                mOutput->updateSound(sound);
            }
        }
        for (SaySoundMap::value_type& snd : mActiveSaySounds)
        {
            Stream* sound = snd.second.mStream.get();
            sound->setBaseVolume(volumeFromType(sound->getPlayType()));
            mOutput->updateStream(sound);
        }
        for (SaySoundMap::value_type& snd : mSaySoundsQueue)
        {
            Stream* sound = snd.second.mStream.get();
            sound->setBaseVolume(volumeFromType(sound->getPlayType()));
            mOutput->updateStream(sound);
        }
        for (const StreamPtr& sound : mActiveTracks)
        {
            sound->setBaseVolume(volumeFromType(sound->getPlayType()));
            mOutput->updateStream(sound.get());
        }
        if (mMusic)
        {
            mMusic->setBaseVolume(volumeFromType(mMusic->getPlayType()));
            mOutput->updateStream(mMusic.get());
        }
        mOutput->finishUpdate();
    }

    void SoundManager::setListenerPosDir(
        const osg::Vec3f& pos, const osg::Vec3f& dir, const osg::Vec3f& up, bool underwater)
    {
        mListenerPos = pos;
        mListenerDir = dir;
        mListenerUp = up;

        mListenerUnderwater = underwater;

        mWaterSoundUpdater.setUnderwater(underwater);
    }

    void SoundManager::setListenerVel(const osg::Vec3f& vel)
    {
        mListenerVel = vel;
    }

    void SoundManager::updatePtr(const MWWorld::ConstPtr& old, const MWWorld::ConstPtr& updated)
    {
        if (!mDialogue.mActor.isEmpty() && mDialogue.mActor.mRef == old.mRef)
            mDialogue.mActor = updated;
        for (SpokenDialogue& remark : mRemarks)
            if (remark.mActor.mRef == old.mRef)
                remark.mActor = updated;

        SoundMap::iterator snditer = mActiveSounds.find(old.mRef);
        if (snditer != mActiveSounds.end())
            snditer->second.mCell = updated.mCell;

        if (const auto it = mSaySoundsQueue.find(old.mRef); it != mSaySoundsQueue.end())
            it->second.mCell = updated.mCell;

        if (const auto it = mActiveSaySounds.find(old.mRef); it != mActiveSaySounds.end())
            it->second.mCell = updated.mCell;
    }

    // Default readAll implementation, for decoders that can't do anything
    // better
    void SoundDecoder::readAll(std::vector<char>& output)
    {
        size_t total = output.size();
        size_t got;

        output.resize(total + 32768);
        while ((got = read(&output[total], output.size() - total)) > 0)
        {
            total += got;
            output.resize(total * 2);
        }
        output.resize(total);
    }

    const char* getSampleTypeName(SampleType type)
    {
        switch (type)
        {
            case SampleType_UInt8:
                return "U8";
            case SampleType_Int16:
                return "S16";
            case SampleType_Float32:
                return "Float32";
        }
        return "(unknown sample type)";
    }

    const char* getChannelConfigName(ChannelConfig config)
    {
        switch (config)
        {
            case ChannelConfig_Mono:
                return "Mono";
            case ChannelConfig_Stereo:
                return "Stereo";
            case ChannelConfig_Quad:
                return "Quad";
            case ChannelConfig_5point1:
                return "5.1 Surround";
            case ChannelConfig_7point1:
                return "7.1 Surround";
        }
        return "(unknown channel config)";
    }

    size_t framesToBytes(size_t frames, ChannelConfig config, SampleType type)
    {
        switch (config)
        {
            case ChannelConfig_Mono:
                frames *= 1;
                break;
            case ChannelConfig_Stereo:
                frames *= 2;
                break;
            case ChannelConfig_Quad:
                frames *= 4;
                break;
            case ChannelConfig_5point1:
                frames *= 6;
                break;
            case ChannelConfig_7point1:
                frames *= 8;
                break;
        }
        switch (type)
        {
            case SampleType_UInt8:
                frames *= 1;
                break;
            case SampleType_Int16:
                frames *= 2;
                break;
            case SampleType_Float32:
                frames *= 4;
                break;
        }
        return frames;
    }

    size_t bytesToFrames(size_t bytes, ChannelConfig config, SampleType type)
    {
        return bytes / framesToBytes(1, config, type);
    }

    void SoundManager::clear()
    {
        stopPreview();
        mLastSpeaker = {};
        stopDialogue();
        for (const SpokenDialogue& remark : mRemarks)
            Speech::cancel(*remark.mLine);
        mRemarks.clear();
        stopMusic();
        mMusicType = MusicType::Normal;

        for (SoundMap::value_type& snd : mActiveSounds)
        {
            for (SoundBufferRefPair& sndbuf : snd.second.mList)
            {
                mOutput->finishSound(sndbuf.first.get());
                mSoundBuffers.release(*sndbuf.second);
            }
        }
        mActiveSounds.clear();
        mUnderwaterSound = nullptr;
        mNearWaterSound = nullptr;

        for (SaySoundMap::value_type& snd : mSaySoundsQueue)
            mOutput->finishStream(snd.second.mStream.get());
        mSaySoundsQueue.clear();

        for (SaySoundMap::value_type& snd : mActiveSaySounds)
            mOutput->finishStream(snd.second.mStream.get());
        mActiveSaySounds.clear();

        for (StreamPtr& sound : mActiveTracks)
            mOutput->finishStream(sound.get());
        mActiveTracks.clear();
        mLastWarmedCell = nullptr;
        mPlaybackPaused = false;
        std::fill(std::begin(mPausedSoundTypes), std::end(mPausedSoundTypes), 0);
    }
}
