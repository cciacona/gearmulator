#pragma once

#include "synthLib/stereoPeakLimiter.h"

#include "jucePlayerLib/midiPlayer.h"
#include "jucePlayerLib/audioRouting.h"
#include "jucePlayerLib/midiInputRouting.h"
#include "jucePlayerLib/portMidiBridge.h"

#include "88lib/hardwareDevice.h"
#include "88lib/gs/partState.h"
#include "88lib/mt32/presets.h"
#include "88lib/mt32/stateTracker.h"

#include "synthLib/plugin.h"
#include "synthLib/resampler.h"
#include "synthLib/wavWriter.h"

#include "juce_audio_devices/juce_audio_devices.h"
#include "juce_audio_processors/juce_audio_processors.h"
#include "juce_core/juce_core.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace emu88Player
{

	class Processor final : public juce::AudioProcessor, juce::AsyncUpdater
	{
	public:
		void setRouting(jucePlayer::AudioRouting* audio, jucePlayer::MidiInputRouting* midi)
		{ m_audioRouting = audio; m_midiInputRouting = midi; }
		jucePlayer::AudioRouting* audioRouting() const { return m_audioRouting; }
		jucePlayer::MidiInputRouting* midiInputRouting() const { return m_midiInputRouting; }
		Processor();
		~Processor() override;

		void prepareToPlay(double _sampleRate, int _maximumBlockSize) override;
		void releaseResources() override {}
		bool isBusesLayoutSupported(const BusesLayout& _layouts) const override;
		void processBlock(juce::AudioBuffer<float>& _buffer, juce::MidiBuffer& _midi) override;

		// The device can change its clock at any time, but switching the resampler over builds
		// and prewarms new filters. processBlock() only notes the new rate down; this applies it.
		void handleAsyncUpdate() override;

		juce::AudioProcessorEditor* createEditor() override;
		bool hasEditor() const override { return true; }
		const juce::String getName() const override { return "88emuPlayer"; }
		bool acceptsMidi() const override { return true; }
		bool producesMidi() const override { return true; }
		bool isMidiEffect() const override { return false; }
		double getTailLengthSeconds() const override { return 600.0; }
		int getNumPrograms() override { return 1; }
		int getCurrentProgram() override { return 0; }
		void setCurrentProgram(int) override {}
		const juce::String getProgramName(int) override { return "Default"; }
		void changeProgramName(int, const juce::String&) override {}
		void getStateInformation(juce::MemoryBlock& _destination) override;
		void setStateInformation(const void* _data, int _sizeInBytes) override;

		bool isStandalone() const { return wrapperType == wrapperType_Standalone; }
		uint32_t deviceGeneration() const { return m_deviceGenerationAtomic.load(std::memory_order_acquire); }

		emu88Lib::HardwareDevice* hardware() const { return m_device.get(); }
		jucePlayer::MidiPlayer& midiPlayer() { return m_midiPlayer; }
		// Live MIDI from an input, for the part groups set in _groups (bit n: group n). Called from
		// the MIDI thread; the audio callback picks it up with the input's timing.
		void addLiveMidi(const juce::MidiMessage& _message, uint8_t _groups);
		const jucePlayer::MidiPlayer& midiPlayer() const { return m_midiPlayer; }
		static constexpr float kMinimumOutputGain = 0.0f;
		static constexpr float kUnityOutputGain = 1.0f;
		static constexpr float kMaximumOutputGain = 2.0f;
		static constexpr int kNumChannelBuses = 16;
		struct ChannelRoutingStatus
		{
			bool enabled = false;
			bool syncing = false;
			bool poweredOn = false;
			bool validRom = false;
			uint16_t enabledAuxBusMask = 0;
			uint16_t activeChannelMask = 0;
			uint16_t failedChannelMask = 0;

			bool operator==(const ChannelRoutingStatus& _o) const
			{
				return enabled == _o.enabled && syncing == _o.syncing &&
				       poweredOn == _o.poweredOn && validRom == _o.validRom &&
				       enabledAuxBusMask == _o.enabledAuxBusMask &&
				       activeChannelMask == _o.activeChannelMask &&
				       failedChannelMask == _o.failedChannelMask;
			}
			bool operator!=(const ChannelRoutingStatus& _o) const { return !(*this == _o); }
		};
		void setReverseOutputChannels(bool reverse) { m_reverseOutputChannels.store(reverse); }
		bool separateChannelOutputs() const { return m_separateChannelOutputs.load(std::memory_order_acquire); }
		void setSeparateChannelOutputs(bool _enabled, bool _async = false);
		ChannelRoutingStatus channelRoutingStatus() const;
		bool autoDisableGlobalReverb() const
		{
			return m_autoDisableReverbParam ? m_autoDisableReverbParam->get()
			                                : m_autoDisableGlobalReverb.load(std::memory_order_relaxed);
		}
		void setAutoDisableGlobalReverb(bool _enabled);
		bool autoDisableGlobalChorus() const
		{
			return m_autoDisableChorusParam ? m_autoDisableChorusParam->get()
			                                : m_autoDisableGlobalChorus.load(std::memory_order_relaxed);
		}
		void setAutoDisableGlobalChorus(bool _enabled);
		float outputGain() const
		{
			return m_outputGainParam ? m_outputGainParam->get() : m_outputGain.load(std::memory_order_relaxed);
		}
		void setOutputGain(float _gain);
		bool outputLimiterEnabled() const
		{
			return m_limiterParam ? m_limiterParam->get() : m_limiterEnabled.load(std::memory_order_relaxed);
		}
		void setOutputLimiterEnabled(bool enabled);
		synthLib::Resampler::Mode resamplerMode() const;
		void setResamplerMode(synthLib::Resampler::Mode _mode);
		emu88Lib::AnalogOutputMode analogOutputMode() const { return m_analogOutputMode; }
		void setAnalogOutputMode(emu88Lib::AnalogOutputMode _mode);
		bool portMidiEnabled() const { return m_portMidiEnabled.load(std::memory_order_acquire); }
		void setPortMidiEnabled(bool _enabled);
		emu88Lib::DeviceModel deviceModel() const { return m_deviceModel; }
		bool setDeviceModel(emu88Lib::DeviceModel _model);
		bool restartDevice();
		bool isPoweredOn() const { return m_device != nullptr; }
		bool setPower(bool enabled, uint32_t heldButtons = 0);
		void sendGmReset();
		void sendGm2Reset();
		void sendGsReset();
		// The MT-32 and CM boards' "all parameters reset", the only reset they answer to.
		void sendRolandLaReset();
		// The device's own reset, whichever of the above that is.
		void sendDeviceReset();
		// Hold pedal up and All Notes Off on every channel: what stops a note on any board.
		void sendAllNotesOff();
		// Hands MIDI to the board, each event on its own port.
		void sendMidiEvents(const std::vector<synthLib::SMidiEvent>& _events);

		// What the board's parts are set to, as far as the MIDI it received tells: live input, the song player and
		// the part editor's edits all go through it, see emu88Lib::gs::PartStateTracker.
		const emu88Lib::gs::PartStateTracker& partState() const { return m_partState; }
		// The parts that received a channel message since the last call, a bit per part, for the part editor; kept
		// only while it is enabled, see emu88Lib::PartActivity
		void setPartActivityEnabled(bool _enabled);
		uint64_t takePartActivity() { return m_partState.takeActivity() | m_laActivity.take(); }

		// The same for the boards that speak the MT-32 dialect, the MT-32, CM-32L, CM-32P and CM-64: their memory as
		// far as the MIDI they received tells, see emu88Lib::mt32::StateTracker
		const emu88Lib::mt32::StateTracker& laState() const { return m_laState; }
		// Their parts by channel for the activity, a bit per part as the part editor numbers them: the part editor
		// keeps it from the memory it shows, where the channels are. The MV-30's too.
		void setLaPartListeners(const emu88Lib::PartActivity::Listeners& _listeners)
		{
			m_laActivity.setListeners(_listeners);
		}
		// Their preset timbres and tones' names, read from their ROMs when the board was loaded; null for another
		// board, laPresetsError() says what is missing. The copy in laState() knows the presets from the start.
		const std::shared_ptr<const emu88Lib::mt32::PresetCatalog>& laPresets() const { return m_laPresets; }
		const std::string& laPresetsError() const { return m_laPresetsError; }
		// The board's tones and drum sets, read from its ROMs when it was loaded; null for a board the part editor
		// does not know or whose ROMs it could not read, toneCatalogError() says which.
		const std::shared_ptr<const emu88Lib::gs::ToneCatalog>& toneCatalog() const { return m_toneCatalog; }
		const std::string& toneCatalogError() const { return m_toneCatalogError; }

		// A data request (RQ1) for the board, on the port of the part group it asks about, and the address its
		// answer comes back with. The LA boards answer a long one in pieces of 256 bytes, the last of which ends
		// size bytes after the address; they need the time to send them.
		struct DataRequest
		{
			std::vector<uint8_t> sysex;
			uint8_t port = 0;
			uint32_t address = 0;
			uint32_t size = 0;
			double timeoutSeconds = 0.1;
		};

		struct DataRequestStatus
		{
			bool running = false;
			size_t total = 0;
			size_t done = 0;
			size_t answered = 0;
			std::string error;
		};

		// Sends the requests one at a time and runs the board ahead of the audio, as fast as it goes, until it
		// answered each or let it pass; the answers update partState(), or laState() on the boards of the MT-32
		// dialect. The run has a thread of its own, and while it lasts the player is silent and the song holds.
		// False if one is in progress or there is no board.
		bool startDataRequests(std::vector<DataRequest> _requests);
		DataRequestStatus dataRequestStatus() const;

		// Capture audio to a scratch WAV on a writer thread until the user saves it.
		bool isRecording() const { return m_recording.load(std::memory_order_relaxed); }
		bool startRecording();
		juce::File stopRecording();
		std::unique_ptr<juce::PropertiesFile> takeConfigOwnership();
		void useConfig(juce::PropertiesFile& _config);

		juce::PropertiesFile& config() const { return *m_config; }
		const std::string& dataFolder() const { return m_dataFolder; }
		const std::string& romFolder() const { return m_romFolder; }
		bool hasValidRom() const { return m_device && m_device->isValid(); }

		// Offline startup work for the next device load, see emu88Lib::BootOptions. The running
		// board keeps the state it booted with.
		emu88Lib::BootOptions bootOptions() const;
		void setBootOptions(const emu88Lib::BootOptions& _boot);

		// The card slots the boards have: the PCM card of the CM-32P, the CM-64 and the MV-30, and the
		// style card of the PRO-E.
		enum class CardSlot { Pcm, Style };
		// Whether the board has the slot.
		static bool hasCardSlot(CardSlot _slot, emu88Lib::DeviceModel _model);
		// The card in the slot, by the path of its image; empty for no card.
		std::string cardPath(CardSlot _slot) const;
		// Loads the card at _path for every board with the slot from the next device load on and remembers
		// the path; an empty one empties the slot. On failure nothing changes and _error says why.
		bool setCardPath(CardSlot _slot, const std::string& _path, std::string& _error);
		// The cards in the style card image, one label each: several for a multi-card's dump.
		std::vector<std::string> styleCardLabels() const;
		// Which card of the image is in the slot; a new image starts with its first.
		size_t styleCardIndex() const;
		// Puts card _index of the image in the slot from the next device load on and remembers it.
		bool setStyleCardIndex(size_t _index);

		// A board can only be selected once every ROM the registry lists for it
		// is present; the device menu offers the rest greyed out.
		static bool isModelAvailable(emu88Lib::DeviceModel _model);
		// The board to fall back to when the configured one is not available.
		static std::optional<emu88Lib::DeviceModel> firstAvailableModel();

		static std::unique_ptr<juce::PropertiesFile> createConfig(const std::string& _dataFolder);

	private:
		class ChannelWorkerPool;

		struct ChannelSlot
		{
			std::unique_ptr<emu88Lib::HardwareDevice> device;
			std::unique_ptr<synthLib::Plugin> engine;
			synthLib::StereoPeakLimiter limiter;
			emu88Lib::DeviceModel model = emu88Lib::DeviceModel::Sc88Pro;
			std::array<uint8_t, 128> noteCounts{};
			uint16_t activeNotes = 0;
			bool sustainHeld = false;
			bool sleeping = false;
			uint32_t silentSamples = 0;
			std::vector<synthLib::SMidiEvent> discardMidiOut;
		};

		static BusesProperties makeBusesProperties();
		bool isOutputBusEnabled(int _busIndex) const;
		void syncChannelEngines(bool _suspendAudio = true);
		void scheduleChannelEngineSync();
		void stopChannelEngineSyncThread();
		void clearChannelEngines();
		void syncChannelSlotFromPartState(uint8_t _channel, synthLib::Plugin& _engine) const;
		void applyAutoEffectOverridesToEngine(synthLib::Plugin& _engine, bool _applyReverb, bool _applyChorus,
		                                      bool _reverbOff, bool _chorusOff) const;
		void applyAutoEffectOverridesLocked(bool _applyReverb, bool _applyChorus);
		void dispatchMidiToEnginesLocked(const synthLib::SMidiEvent& _event);
		void updateSlotNoteState(ChannelSlot& _slot, const synthLib::SMidiEvent& _event);

		synthLib::DeviceCreateParams createDeviceParams(emu88Lib::DeviceModel _model) const;
		bool replaceDevice(emu88Lib::DeviceModel _model, bool _persistModel, uint32_t heldButtons = 0);
		bool setCardPathInternal(CardSlot _slot, const std::string& _path, bool _persistConfig, std::string& _error);
		uint8_t midiPortCount() const;
		void sendSystemExclusive(const std::vector<uint8_t>& _bytes);
		// Every message for the board goes through here, under the callback lock, so that the part state sees it.
		void deliverMidi(const synthLib::SMidiEvent& _event);
		void runDataRequests(const std::vector<DataRequest>& _requests, uint32_t _generation);

		void finishDataRequests(const std::string& _error);
		void recordBlock(const juce::AudioBuffer<float>& _buffer);
		void addMidiBuffer(const juce::MidiBuffer& _midi, uint8_t _port, synthLib::MidiEventSource _source);
		// Drains the live-input collectors for one block, passing them on only if _deliver.
		void takeLiveMidi(int _samples, bool _deliver);

		jucePlayer::AudioRouting* m_audioRouting = nullptr;
		jucePlayer::MidiInputRouting* m_midiInputRouting = nullptr;
		std::string m_dataFolder;
		std::string m_romFolder;
		std::unique_ptr<juce::PropertiesFile> m_ownedConfig;
		juce::PropertiesFile* m_config = nullptr;
		std::unique_ptr<emu88Lib::HardwareDevice> m_device;
		std::unique_ptr<synthLib::Plugin> m_engine;
		std::unique_ptr<jucePlayer::PortMidiBridge> m_portMidiBridge;
		jucePlayer::MidiPlayer m_midiPlayer;
		// The cards in every board with the slot this session loads, see cardPath().
		std::vector<uint8_t> m_pcmCard;
		std::vector<uint8_t> m_styleCard;
		// The style card image m_styleCard is one card of, see styleCardIndex().
		std::vector<uint8_t> m_styleCardImage;
		emu88Lib::DeviceModel m_deviceModel = emu88Lib::DeviceModel::Sc88Pro;
		std::atomic<bool> m_reverseOutputChannels{false};
		std::atomic<bool> m_separateChannelOutputs{false};
		std::atomic<bool> m_autoDisableGlobalReverb{false};
		std::atomic<bool> m_autoDisableGlobalChorus{false};
		std::atomic<float> m_outputGain{kUnityOutputGain};
		std::atomic<bool> m_limiterEnabled{false};
		juce::AudioParameterFloat* m_outputGainParam = nullptr;
		juce::AudioParameterBool* m_limiterParam = nullptr;
		juce::AudioParameterBool* m_autoDisableReverbParam = nullptr;
		juce::AudioParameterBool* m_autoDisableChorusParam = nullptr;
		bool m_appliedAutoDisableReverb = false;
		bool m_appliedAutoDisableChorus = false;
		uint64_t m_pendingBootEffectSamples = 0;
		synthLib::StereoPeakLimiter m_outputLimiter;
		std::array<ChannelSlot, kNumChannelBuses> m_channelSlots;
		uint16_t m_separatedChannelMask = 0;
		std::atomic<uint16_t> m_separatedChannelMaskAtomic{0};
		std::atomic<uint16_t> m_failedChannelMaskAtomic{0};
		std::atomic<bool> m_poweredOnAtomic{false};
		std::atomic<bool> m_hasValidRomAtomic{false};
		std::atomic<bool> m_channelSyncing{false};
		std::atomic<bool> m_channelSyncStopAtomic{false};
		std::mutex m_channelSyncMutex;
		std::mutex m_channelSyncQueueMutex;
		std::condition_variable m_channelSyncCv;
		std::thread m_channelSyncThread;
		bool m_channelSyncRequested = false;
		bool m_channelSyncStop = false;
		std::unique_ptr<ChannelWorkerPool> m_workerPool;
		std::vector<float> m_scratchLeft;
		std::vector<float> m_scratchRight;
		std::atomic<int> m_resamplerMode{static_cast<int>(synthLib::Resampler::Mode::MameHq)};
		emu88Lib::AnalogOutputMode m_analogOutputMode = emu88Lib::AnalogOutputMode::Off;
		std::atomic<bool> m_portMidiEnabled{true};
		emu88Lib::BootOptions m_bootOptions;
		std::string m_pcmCardPath;
		std::string m_styleCardPath;
		size_t m_styleCardIndex = 0;

		// One collector per part group, filled by jucePlayer::MidiInputRouting from the MIDI thread and drained
		// by processBlock(), so live input keeps its timing within the block.
		std::array<juce::MidiMessageCollector, 4> m_liveMidi;
		juce::MidiBuffer m_liveMidiBlock;

		emu88Lib::gs::PartStateTracker m_partState;
		emu88Lib::mt32::StateTracker m_laState;
		emu88Lib::PartActivity m_laActivity;
		// Whether the board speaks the MT-32 dialect, so that its MIDI goes to m_laState. Set under the callback lock.
		bool m_laDialect = false;
		// Whether the part activity comes from m_laActivity's listeners: the MT-32 dialect's boards and the MV-30,
		// which have one MIDI IN and parts whose channels the part editor knows
		bool m_listenerActivity = false;
		std::shared_ptr<const emu88Lib::mt32::PresetCatalog> m_laPresets;
		std::string m_laPresetsError;
		std::shared_ptr<const emu88Lib::gs::ToneCatalog> m_toneCatalog;
		std::string m_toneCatalogError;
		// Changes under the callback lock whenever the board does, so that a data request run notices.
		uint32_t m_deviceGeneration = 0;
		std::atomic<uint32_t> m_deviceGenerationAtomic{0};
		std::thread m_dataRequestThread;
		// Set and cleared under the callback lock: processBlock() leaves the board to the run while it is set.
		std::atomic<bool> m_dataRequestsRunning{false};
		std::atomic<bool> m_dataRequestsAbort{false};
		mutable std::mutex m_dataRequestMutex;
		DataRequestStatus m_dataRequestStatus;

		// Touched by the audio callback, so every change is made under
		// getCallbackLock(). m_recording only mirrors m_recorder for the editor.
		std::unique_ptr<synthLib::AsyncWriter> m_recorder;
		std::vector<uint32_t> m_recordBlock;
		juce::File m_recordingFile;
		uint64_t m_recordedFrames = 0;
		std::atomic<bool> m_recording{false};

		JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Processor)
	};
}
