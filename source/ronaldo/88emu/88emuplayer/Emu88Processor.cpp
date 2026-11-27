#include "88emuplayer/Emu88Processor.h"
#include "88emuplayer/app/Emu88LaunchOptions.h"

#include "88emuplayer/ui/Emu88Editor.h"
#include "jucePlayerLib/portMidiBridge.h"

#include "88lib/boards/proe.h"
#include "88lib/gs/efx.h"
#include "88lib/gs/gs.h"
#include "88lib/mt32/mt32.h"
#include "88lib/rom/romloader.h"

#include "baseLib/filesystem.h"
#include "baseLib/md5.h"


namespace emu88Player
{
	namespace
	{
		constexpr auto g_deviceModelKey = "deviceModel";
		constexpr auto g_outputGainKey = "outputGain";
		constexpr auto g_factoryResetOnLoadKey = "factoryResetOnLoad";
		constexpr auto g_fastBootKey = "fastBoot";
		constexpr auto g_pluginFastBootKey = "pluginFastBoot";
		constexpr auto g_separateChannelOutputsKey = "separateChannelOutputs";
		constexpr auto g_autoDisableGlobalReverbKey = "autoDisableGlobalReverb";
		constexpr auto g_autoDisableGlobalChorusKey = "autoDisableGlobalChorus";
		constexpr auto g_pcmCardPathKey = "pcmCardPath";
		constexpr auto g_styleCardPathKey = "styleCardPath";
		constexpr auto g_styleCardIndexKey = "styleCardIndex";

		constexpr uint32_t g_gsReverbMacro = 0x400130;
		constexpr uint32_t g_gsReverbLevel = 0x400133;
		constexpr uint32_t g_gsChorusMacro = 0x400138;
		constexpr uint32_t g_gsChorusLevel = 0x40013a;
		constexpr uint32_t g_gsChorusToReverb = 0x40013f;
		constexpr uint32_t g_gsChorusToDelay = 0x400140;
		constexpr uint8_t g_gsDefaultEffectLevel = 64;
		constexpr uint32_t g_mt32ReverbLevel = 0x100003;
		constexpr uint8_t g_mt32DefaultReverbLevel = 5;

		bool isRolandRq1Sysex(const synthLib::SysexBuffer& _sysex)
		{
			return _sysex.size() >= 6 && _sysex[0] == 0xf0 && _sysex[1] == 0x41 &&
			       (_sysex[3] == emu88Lib::gs::g_modelId || _sysex[3] == emu88Lib::mt32::g_modelId) &&
			       _sysex[4] == emu88Lib::gs::g_cmdRq1;
		}

		bool isResetEvent(const synthLib::SMidiEvent& _event)
		{
			const auto& s = _event.sysex;
			if(s.size() == 6 && s[0] == 0xf0 && s[1] == 0x7e && s[3] == 0x09 && (s[4] == 0x01 || s[4] == 0x03))
				return true;
			emu88Lib::gs::Dt1 gsDt1;
			if(emu88Lib::gs::parseDt1(s.data(), s.size(), gsDt1) &&
			   ((gsDt1.address == emu88Lib::gs::g_gsReset && gsDt1.size >= 1 && gsDt1.data[0] == 0x00) ||
			    gsDt1.address == emu88Lib::gs::g_systemModeSet))
				return true;
			emu88Lib::mt32::Dt1 mtDt1;
			if(emu88Lib::mt32::parseDt1(s.data(), s.size(), mtDt1) && ((mtDt1.address >> 16) & 0x7f) == 0x7f)
				return true;
			return false;
		}

		const char* cardPathKey(const Processor::CardSlot _slot)
		{
			return _slot == Processor::CardSlot::Style ? g_styleCardPathKey : g_pcmCardPathKey;
		}

		std::vector<uint8_t> loadCard(const Processor::CardSlot _slot, const juce::File& _file)
		{
			return _slot == Processor::CardSlot::Style ? loadStyleCard(_file) : loadPcmCard(_file);
		}

		std::shared_ptr<const emu88Lib::gs::ToneCatalog> loadToneCatalog(const emu88Lib::DeviceModel _model,
			std::string& _error)
		{
			_error.clear();
			if(!emu88Lib::gs::isPartEditorModel(_model))
				return {};
			return emu88Lib::gs::loadToneCatalog(_model, _error);
		}

		// The preset timbres that the copy of the MT-32 dialect's boards knows from the start
		emu88Lib::mt32::StateTracker::Presets presetTimbres(
			const std::shared_ptr<const emu88Lib::mt32::PresetCatalog>& _presets)
		{
			return _presets ? _presets->allTimbres() : emu88Lib::mt32::StateTracker::Presets{};
		}
	}

	class Processor::ChannelWorkerPool
	{
	public:
		using TaskFn = void(*)(void*, size_t);

		explicit ChannelWorkerPool(const size_t _workerCount)
		{
			m_workers.reserve(_workerCount);
			for(size_t i = 0; i < _workerCount; ++i)
				m_workers.emplace_back([this] { workerLoop(); });
		}

		~ChannelWorkerPool()
		{
			{
				std::lock_guard lock(m_mutex);
				m_stop = true;
				++m_epoch;
			}
			m_cvStart.notify_all();
			for(auto& w : m_workers)
			{
				if(w.joinable())
					w.join();
			}
		}

		void run(const size_t _taskCount, const TaskFn _fn, void* _ctx)
		{
			if(_taskCount == 0 || !_fn)
				return;
			if(_taskCount == 1 || m_workers.empty())
			{
				for(size_t i = 0; i < _taskCount; ++i)
					_fn(_ctx, i);
				return;
			}

			const size_t participants = m_workers.size() + 1;
			{
				std::lock_guard lock(m_mutex);
				m_taskCount = _taskCount;
				m_fn = _fn;
				m_ctx = _ctx;
				m_nextIndex.store(0, std::memory_order_relaxed);
				m_remaining.store(participants, std::memory_order_release);
				++m_epoch;
			}
			m_cvStart.notify_all();

			executeBatch(_taskCount, _fn, _ctx);

			if(m_remaining.fetch_sub(1, std::memory_order_acq_rel) > 1)
			{
				std::unique_lock doneLock(m_doneMutex);
				m_cvDone.wait(doneLock, [this] { return m_remaining.load(std::memory_order_acquire) == 0; });
			}
		}

	private:
		void executeBatch(const size_t _taskCount, const TaskFn _fn, void* _ctx)
		{
			for(;;)
			{
				const size_t idx = m_nextIndex.fetch_add(1, std::memory_order_relaxed);
				if(idx >= _taskCount)
					break;
				_fn(_ctx, idx);
			}
		}

		void workerLoop()
		{
			uint64_t seenEpoch = 0;
			for(;;)
			{
				size_t taskCount = 0;
				TaskFn fn = nullptr;
				void* ctx = nullptr;
				{
					std::unique_lock lock(m_mutex);
					m_cvStart.wait(lock, [this, &seenEpoch] { return m_stop || m_epoch != seenEpoch; });
					if(m_stop)
						return;
					seenEpoch = m_epoch;
					taskCount = m_taskCount;
					fn = m_fn;
					ctx = m_ctx;
				}
				executeBatch(taskCount, fn, ctx);
				if(m_remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
				{
					std::lock_guard doneLock(m_doneMutex);
					m_cvDone.notify_one();
				}
			}
		}

		std::mutex m_mutex;
		std::condition_variable m_cvStart;
		std::mutex m_doneMutex;
		std::condition_variable m_cvDone;
		bool m_stop = false;
		uint64_t m_epoch = 0;
		size_t m_taskCount = 0;
		TaskFn m_fn = nullptr;
		void* m_ctx = nullptr;
		std::atomic<size_t> m_nextIndex{0};
		std::atomic<size_t> m_remaining{0};
		std::vector<std::thread> m_workers;
	};

	Processor::BusesProperties Processor::makeBusesProperties()
	{
		auto props = BusesProperties().withOutput("Main / Ch 1", juce::AudioChannelSet::stereo(), true);
		for(int i = 1; i < kNumChannelBuses; ++i)
			props = props.withOutput("Channel " + juce::String(i + 1), juce::AudioChannelSet::stereo(), false);
		return props;
	}

	Processor::Processor()
		: juce::AudioProcessor(makeBusesProperties()),
		  m_dataFolder(defaultDataFolder()),
		  m_romFolder(standaloneLaunch && standaloneLaunch->has("rom-dir")
			? launchFile(standaloneLaunch->get("rom-dir")).getFullPathName().toStdString()
			: defaultDataFolder() + "roms/"),
		  m_ownedConfig(standaloneConfig ? nullptr : createConfig(m_dataFolder)),
		  m_config(standaloneConfig ? standaloneConfig : m_ownedConfig.get())
	{
		m_outputGainParam = new juce::AudioParameterFloat(
			juce::ParameterID{"outputGain", 1}, "Output Gain",
			juce::NormalisableRange<float>{kMinimumOutputGain, kMaximumOutputGain, 0.001f},
			kUnityOutputGain);
		addParameter(m_outputGainParam);

		m_limiterParam = new juce::AudioParameterBool(
			juce::ParameterID{"outputLimiter", 1}, "Output Limiter", false);
		addParameter(m_limiterParam);

		m_autoDisableReverbParam = new juce::AudioParameterBool(
			juce::ParameterID{"autoDisableGlobalReverb", 1}, "Disable Global Reverb", false);
		addParameter(m_autoDisableReverbParam);

		m_autoDisableChorusParam = new juce::AudioParameterBool(
			juce::ParameterID{"autoDisableGlobalChorus", 1}, "Disable Global Chorus", false);
		addParameter(m_autoDisableChorusParam);

		if(!standaloneLaunch || !standaloneLaunch->has("rom-dir"))
			(void)juce::File(m_romFolder).createDirectory();
		configureRomSearchPaths(standaloneLaunch ? *standaloneLaunch : LaunchOptions{});
		// Live MIDI can arrive before the audio device starts; prepareToPlay() sets the real rate.
		for(auto& collector : m_liveMidi)
			collector.reset(44100.0);

		const auto configuredModel = m_config->getIntValue(g_deviceModelKey,
			static_cast<int>(emu88Lib::DeviceModel::Sc88Pro));
		if(configuredModel >= 0 && emu88Lib::isDeviceModelValue(static_cast<uint32_t>(configuredModel)))
			m_deviceModel = static_cast<emu88Lib::DeviceModel>(configuredModel);

		// A board is only selectable once every ROM the registry lists for it is
		// present. If the configured one is not, start on the first that is
		// rather than booting into a dead device - the configured choice is left
		// in the config so it comes back once its ROMs turn up.
		if(!(standaloneLaunch && standaloneLaunch->has("device")) && !isModelAvailable(m_deviceModel))
		{
			if(const auto fallback = firstAvailableModel())
				m_deviceModel = *fallback;
		}

		using ResetMode = jucePlayer::MidiPlayer::ResetMode;
		const auto savedReset = m_config->getIntValue("songResetMode", static_cast<int>(ResetMode::Gs));
		m_midiPlayer.setResetMode(synthLib::midi::isResetModeValue(savedReset) ? static_cast<ResetMode>(savedReset)
		                                                                        : ResetMode::Gs);
		m_midiPlayer.setSongGapMs(static_cast<uint32_t>(std::max(0, m_config->getIntValue("songGapMs", 1000))));
		m_midiPlayer.setPortCount(midiPortCount());
		m_midiPlayer.setResetTarget(emu88Lib::resetTarget(m_deviceModel));

		const auto analogMode = m_config->getIntValue("analogOutputMode",
			static_cast<int>(emu88Lib::AnalogOutputMode::Off));
		if(analogMode >= 0 && emu88Lib::isAnalogOutputModeValue(static_cast<uint32_t>(analogMode)))
			m_analogOutputMode = static_cast<emu88Lib::AnalogOutputMode>(analogMode);

		m_bootOptions.factoryReset = m_config->getBoolValue(g_factoryResetOnLoadKey, m_bootOptions.factoryReset);
		m_bootOptions.fastBoot = isStandalone()
			? m_config->getBoolValue(g_fastBootKey, m_bootOptions.fastBoot)
			: m_config->getBoolValue(g_pluginFastBootKey, true);
		m_pcmCardPath = m_config->getValue(g_pcmCardPathKey).toStdString();
		m_styleCardPath = m_config->getValue(g_styleCardPathKey).toStdString();

		// The cards chosen in the settings, or this session's --pcm-card, which the launcher
		// has already checked. One that has gone missing since it was chosen leaves its slot
		// empty rather than keeping the player from starting.
		for(const auto slot : {CardSlot::Pcm, CardSlot::Style})
		{
			auto& card = slot == CardSlot::Style ? m_styleCardImage : m_pcmCard;
			if(const auto path = juce::String::fromUTF8(cardPath(slot).c_str());
			   path.isNotEmpty() && juce::File::isAbsolutePath(path))
			{
				try
				{
					card = loadCard(slot, juce::File(path));
				}
				catch(const std::exception&)
				{
					card.clear();
				}
			}
		}
		const auto savedStyleIdx = m_config->getIntValue(g_styleCardIndexKey, 0);
		m_styleCardIndex = savedStyleIdx > 0 && static_cast<size_t>(savedStyleIdx) < emu88Lib::ProE::cardCount(m_styleCardImage)
			? static_cast<size_t>(savedStyleIdx) : 0;
		m_styleCard = emu88Lib::ProE::cardInImage(m_styleCardImage, m_styleCardIndex);
		auto params = createDeviceParams(m_deviceModel);
		m_device = std::make_unique<emu88Lib::HardwareDevice>(params, m_bootOptions, m_pcmCard, m_styleCard);
		m_poweredOnAtomic.store(true, std::memory_order_release);
		m_hasValidRomAtomic.store(m_device->isValid(), std::memory_order_release);
		// Before the engine sees the device, so the first host rate it negotiates already
		// includes the model's oversampling.
		m_device->setAnalogOutputMode(m_analogOutputMode);
		m_engine = std::make_unique<synthLib::Plugin>(m_device.get(), [](synthLib::Device*) { return nullptr; });
		m_toneCatalog = loadToneCatalog(m_deviceModel, m_toneCatalogError);
		m_partState.setModel(m_deviceModel, m_toneCatalog);
		m_laDialect = emu88Lib::mt32::isMt32Model(m_deviceModel);
		m_listenerActivity = m_laDialect || m_deviceModel == emu88Lib::DeviceModel::Mv30;
		m_laPresets = emu88Lib::mt32::loadPresetCatalog(m_deviceModel, m_pcmCard, m_laPresetsError);
		if(m_laDialect)
			m_laState.setModel(m_deviceModel, presetTimbres(m_laPresets));
		// The boards are sound modules, not sequencers: the host clock the
		// engine would otherwise generate is just traffic on their MIDI in.
		m_engine->setMidiClockEnabled(false);
		m_engine->setLatencyBlocks(0);

		const auto configuredMode = m_config->getIntValue("resamplerMode",
			static_cast<int>(synthLib::Resampler::Mode::MameHq));
		const auto mode = configuredMode >= 0 && configuredMode < static_cast<int>(synthLib::Resampler::Mode::Count)
			? static_cast<synthLib::Resampler::Mode>(configuredMode)
			: synthLib::Resampler::Mode::MameHq;
		m_resamplerMode.store(static_cast<int>(mode), std::memory_order_relaxed);
		m_engine->setResamplerMode(mode);

		const auto limiterEnabled = m_config->getBoolValue("outputLimiter", false);
		m_limiterEnabled.store(limiterEnabled, std::memory_order_relaxed);
		static_cast<juce::AudioProcessorParameter*>(m_limiterParam)->setValue(limiterEnabled ? 1.0f : 0.0f);

		const auto gain = std::clamp(
			static_cast<float>(m_config->getDoubleValue(g_outputGainKey, kUnityOutputGain)),
			kMinimumOutputGain, kMaximumOutputGain);
		m_outputGain.store(gain, std::memory_order_relaxed);
		static_cast<juce::AudioProcessorParameter*>(m_outputGainParam)->setValue(m_outputGainParam->convertTo0to1(gain));

		m_separateChannelOutputs.store(!isStandalone() && m_config->getBoolValue(g_separateChannelOutputsKey, false),
		                               std::memory_order_release);

		const bool disableReverb = m_config->getBoolValue(g_autoDisableGlobalReverbKey, false);
		m_autoDisableGlobalReverb.store(disableReverb, std::memory_order_relaxed);
		static_cast<juce::AudioProcessorParameter*>(m_autoDisableReverbParam)->setValue(disableReverb ? 1.0f : 0.0f);
		m_appliedAutoDisableReverb = disableReverb;

		const bool disableChorus = m_config->getBoolValue(g_autoDisableGlobalChorusKey, false);
		m_autoDisableGlobalChorus.store(disableChorus, std::memory_order_relaxed);
		static_cast<juce::AudioProcessorParameter*>(m_autoDisableChorusParam)->setValue(disableChorus ? 1.0f : 0.0f);
		m_appliedAutoDisableChorus = disableChorus;

		if(m_engine && m_device && m_device->isValid() && (disableReverb || disableChorus))
		{
			const juce::ScopedLock lock(getCallbackLock());
			applyAutoEffectOverridesLocked(disableReverb, disableChorus);
			if(!m_bootOptions.fastBoot)
			{
				const double sr = getSampleRate() > 0.0 ? getSampleRate() : 44100.0;
				m_pendingBootEffectSamples = static_cast<uint64_t>(std::max(44100.0, sr) * 1.5);
			}
		}

		// Start the bridge only in standalone mode on backends that provide virtual endpoints.
		const auto portMidiEnabled = isStandalone() && jucePlayer::PortMidiBridge::virtualPortsSupported() &&
			m_config->getBoolValue("portMidiEnabled", true);
		m_portMidiEnabled.store(portMidiEnabled, std::memory_order_release);
		if(isStandalone() && jucePlayer::PortMidiBridge::virtualPortsSupported())
		{
			m_portMidiBridge = std::make_unique<jucePlayer::PortMidiBridge>([this](synthLib::SMidiEvent _event)
			{
				const juce::ScopedLock lock(getCallbackLock());
				// A data request run has the board to itself; what arrives meanwhile is dropped, as the live inputs'
				if(m_engine && _event.port < midiPortCount() && !m_dataRequestsRunning.load(std::memory_order_acquire))
					deliverMidi(_event);
			}, m_config->getValue("virtualPortName", "88emu").toStdString(), 4);
			m_portMidiBridge->setEnabled(portMidiEnabled);
		}
	}

	Processor::~Processor()
	{
		stopChannelEngineSyncThread();
		m_dataRequestsAbort.store(true, std::memory_order_release);
		if(m_dataRequestThread.joinable())
			m_dataRequestThread.join();
		// A take that was never saved is scratch data, so it goes with the app.
		stopRecording().deleteFile();
		m_portMidiBridge.reset();
		clearChannelEngines();
		m_workerPool.reset();
	}

	std::unique_ptr<juce::PropertiesFile> Processor::createConfig(const std::string& _dataFolder)
	{
		juce::PropertiesFile::Options options;
		options.applicationName = "DSP56300Emulator_SC88Hardware";
		options.filenameSuffix = ".settings";
		options.folderName = "DSP56300Emulator_SC88Hardware";
		options.osxLibrarySubFolder = "Application Support/DSP56300Emulator_SC88Hardware";

		const auto configFolder = juce::File(_dataFolder).getChildFile("config");
		(void)configFolder.createDirectory();
		auto config = std::make_unique<juce::PropertiesFile>(
			configFolder.getChildFile("88emuPlayer.xml"), options);

		// Older builds let JUCE's standalone wrapper keep audio/MIDI and window
		// state in its platform-default file. Import those values once when the
		// consolidated Documents configuration does not already contain them.
		juce::PropertiesFile::Options legacyOptions;
		legacyOptions.applicationName = "88emuPlayer";
		legacyOptions.filenameSuffix = ".settings";
		legacyOptions.osxLibrarySubFolder = "Application Support";
#if JUCE_LINUX || JUCE_BSD
		legacyOptions.folderName = "~/.config";
#endif
		juce::PropertiesFile legacy(legacyOptions);
		bool imported = false;
		for(const auto* key : {"audioSetup", "shouldMuteInput", "windowX", "windowY", "lastStateFile"})
		{
			if(config->containsKey(key) || !legacy.containsKey(key))
				continue;
			config->setValue(key, legacy.getValue(key));
			imported = true;
		}
		if(imported)
			config->saveIfNeeded();

		return config;
	}

	bool Processor::isModelAvailable(const emu88Lib::DeviceModel _model)
	{
		return emu88Lib::RomLoader::isDeviceAvailable(_model);
	}

	std::optional<emu88Lib::DeviceModel> Processor::firstAvailableModel()
	{
		for(const auto model : emu88Lib::g_deviceMenuOrder)
		{
			if(isModelAvailable(model))
				return model;
		}
		return {};
	}

	synthLib::DeviceCreateParams Processor::createDeviceParams(const emu88Lib::DeviceModel _model) const
	{
		synthLib::DeviceCreateParams params;
		params.homePath = m_dataFolder;
		params.customData = static_cast<uint32_t>(_model);
		params.romName = emu88Lib::getDeviceProfile(_model).displayName;

		return params;
	}

	emu88Lib::BootOptions Processor::bootOptions() const
	{
		return m_bootOptions;
	}

	void Processor::setBootOptions(const emu88Lib::BootOptions& _boot)
	{
		m_bootOptions = _boot;
		m_config->setValue(g_factoryResetOnLoadKey, _boot.factoryReset);
		m_config->setValue(isStandalone() ? g_fastBootKey : g_pluginFastBootKey, _boot.fastBoot);
		m_config->saveIfNeeded();
	}

	bool Processor::hasCardSlot(const CardSlot _slot, const emu88Lib::DeviceModel _model)
	{
		return _slot == CardSlot::Style ? emu88Lib::hasStyleCardSlot(_model) : emu88Lib::hasPcmCardSlot(_model);
	}

	std::string Processor::cardPath(const CardSlot _slot) const
	{
		return _slot == CardSlot::Style ? m_styleCardPath : m_pcmCardPath;
	}

	bool Processor::setCardPath(const CardSlot _slot, const std::string& _path, std::string& _error)
	{
		return setCardPathInternal(_slot, _path, true, _error);
	}

	bool Processor::setCardPathInternal(const CardSlot _slot, const std::string& _path, const bool _persistConfig,
	                                    std::string& _error)
	{
		std::vector<uint8_t> card;
		const auto path = juce::String::fromUTF8(_path.c_str());
		if(path.isNotEmpty())
		{
			// juce::File asserts on anything relative, and a GUI app's working folder is
			// nothing the user could have meant.
			if(!juce::File::isAbsolutePath(path))
			{
				_error = "Enter the full path to the card image, or choose it with Open.";
				return false;
			}
			try
			{
				card = loadCard(_slot, juce::File(path));
			}
			catch(const std::exception& _e)
			{
				_error = _e.what();
				return false;
			}
		}
		if(_slot == CardSlot::Style)
		{
			m_styleCardImage = std::move(card);
			m_styleCardIndex = 0;
			m_styleCard = emu88Lib::ProE::cardInImage(m_styleCardImage, m_styleCardIndex);
			m_styleCardPath = path.toStdString();
			if(_persistConfig)
				m_config->setValue(g_styleCardIndexKey, 0);
		}
		else
		{
			m_pcmCard = std::move(card);
			m_pcmCardPath = path.toStdString();
		}
		if(_persistConfig)
		{
			m_config->setValue(cardPathKey(_slot), path);
			m_config->saveIfNeeded();
		}
		return true;
	}

	std::vector<std::string> Processor::styleCardLabels() const
	{
		std::vector<std::string> labels;
		for(size_t i = 0; i < emu88Lib::ProE::cardCount(m_styleCardImage); ++i)
			labels.push_back(emu88Lib::ProE::cardLabel(m_styleCardImage, i));
		return labels;
	}

	size_t Processor::styleCardIndex() const
	{
		return m_styleCardIndex < emu88Lib::ProE::cardCount(m_styleCardImage) ? m_styleCardIndex : 0;
	}

	bool Processor::setStyleCardIndex(const size_t _index)
	{
		if(_index >= emu88Lib::ProE::cardCount(m_styleCardImage))
			return false;
		m_styleCardIndex = _index;
		m_styleCard = emu88Lib::ProE::cardInImage(m_styleCardImage, _index);
		m_config->setValue(g_styleCardIndexKey, static_cast<int>(_index));
		m_config->saveIfNeeded();
		return true;
	}

	bool Processor::setDeviceModel(const emu88Lib::DeviceModel _model)
	{
		if(!emu88Lib::isDeviceModelValue(static_cast<uint32_t>(_model)))
			return false;

		if(_model == m_deviceModel && hasValidRom())
		{
			m_config->setValue(g_deviceModelKey, static_cast<int>(_model));
			m_config->saveIfNeeded();
			return true;
		}
		return replaceDevice(_model, true);
	}

	bool Processor::restartDevice()
	{
		return replaceDevice(m_deviceModel, false);
	}

	bool Processor::setPower(const bool enabled, const uint32_t heldButtons)
	{
		if(enabled == isPoweredOn()) return !enabled || hasValidRom();
		if(enabled) return replaceDevice(m_deviceModel, false, heldButtons);

		clearChannelEngines();

		std::unique_ptr<emu88Lib::HardwareDevice> previousDevice;
		std::unique_ptr<synthLib::Plugin> previousEngine;
		{
			const juce::ScopedLock lock(getCallbackLock());
			m_midiPlayer.stop();
			std::vector<synthLib::SMidiEvent> discarded;
			m_midiPlayer.processBlock(discarded, 1, std::max(1.0, getSampleRate()), false);
			previousEngine = std::move(m_engine);
			previousDevice = std::move(m_device);
			m_poweredOnAtomic.store(false, std::memory_order_release);
			m_hasValidRomAtomic.store(false, std::memory_order_release);
			m_pendingBootEffectSamples = 0;
			++m_deviceGeneration;
			m_deviceGenerationAtomic.store(m_deviceGeneration, std::memory_order_release);
		}
		previousEngine.reset();
		previousDevice.reset();
		return true;
	}

	bool Processor::replaceDevice(const emu88Lib::DeviceModel _model, const bool _persistModel, const uint32_t heldButtons)
	{
		if(!emu88Lib::isDeviceModelValue(static_cast<uint32_t>(_model)))
			return false;

		clearChannelEngines();

		// Switching or restarting the board is exactly when the user has just
		// dropped the missing dump into the ROM folder, so look again.
		(void)emu88Lib::RomLoader::rescan();

		auto boot = bootOptions();
		boot.initialPanelButtons = heldButtons;
		auto replacementDevice =
			std::make_unique<emu88Lib::HardwareDevice>(createDeviceParams(_model), boot, m_pcmCard, m_styleCard);
		replacementDevice->setAnalogOutputMode(m_analogOutputMode);
		auto replacementEngine = std::make_unique<synthLib::Plugin>(
			replacementDevice.get(), [](synthLib::Device*) { return nullptr; });
		replacementEngine->setMidiClockEnabled(false);
		replacementEngine->setLatencyBlocks(0);
		if(getSampleRate() > 0.0)
			replacementEngine->setHostSamplerate(static_cast<float>(getSampleRate()), 0.0f);
		if(getBlockSize() > 0)
			replacementEngine->setBlockSize(static_cast<uint32_t>(getBlockSize()));
		replacementEngine->setResamplerMode(resamplerMode());
		std::string catalogError;
		auto catalog = loadToneCatalog(_model, catalogError);
		std::string laPresetsError;
		auto laPresets = emu88Lib::mt32::loadPresetCatalog(_model, m_pcmCard, laPresetsError);
		const auto laPresetTimbres = presetTimbres(laPresets);

		m_midiPlayer.stop();
		suspendProcessing(true);
		std::unique_ptr<emu88Lib::HardwareDevice> previousDevice;
		std::unique_ptr<synthLib::Plugin> previousEngine;
		{
			const juce::ScopedLock lock(getCallbackLock());
			previousEngine = std::move(m_engine);
			previousDevice = std::move(m_device);
			m_device = std::move(replacementDevice);
			m_engine = std::move(replacementEngine);
			m_poweredOnAtomic.store(m_device != nullptr, std::memory_order_release);
			m_hasValidRomAtomic.store(m_device && m_device->isValid(), std::memory_order_release);
			m_deviceModel = _model;
			++m_deviceGeneration;
			m_deviceGenerationAtomic.store(m_deviceGeneration, std::memory_order_release);
			m_partState.setModel(_model, catalog);
			m_laDialect = emu88Lib::mt32::isMt32Model(_model);
			m_listenerActivity = m_laDialect || _model == emu88Lib::DeviceModel::Mv30;
			if(m_laDialect)
				m_laState.setModel(_model, laPresetTimbres);
			m_midiPlayer.setPortCount(midiPortCount());
			m_midiPlayer.setResetTarget(emu88Lib::resetTarget(_model));

			const bool disableRev = m_autoDisableGlobalReverb.load(std::memory_order_relaxed);
			const bool disableCho = m_autoDisableGlobalChorus.load(std::memory_order_relaxed);
			m_appliedAutoDisableReverb = disableRev;
			m_appliedAutoDisableChorus = disableCho;
			m_pendingBootEffectSamples = 0;
			if(m_engine && m_device && m_device->isValid() && (disableRev || disableCho))
			{
				applyAutoEffectOverridesLocked(disableRev, disableCho);
				if(!boot.fastBoot)
				{
					const double sr = getSampleRate() > 0.0 ? getSampleRate() : 44100.0;
					m_pendingBootEffectSamples = static_cast<uint64_t>(std::max(44100.0, sr) * 1.5);
				}
			}
		}
		suspendProcessing(false);
		m_toneCatalog = std::move(catalog);
		m_toneCatalogError = std::move(catalogError);
		m_laPresets = std::move(laPresets);
		m_laPresetsError = std::move(laPresetsError);

		// The engine only borrows its device, so destroy it before the board it
		// references. Do this after resuming callbacks to keep teardown off the
		// real-time path.
		previousEngine.reset();
		previousDevice.reset();

		if(_persistModel)
		{
			m_config->setValue(g_deviceModelKey, static_cast<int>(_model));
			m_config->saveIfNeeded();
		}

		syncChannelEngines(true);
		return hasValidRom();
	}

	void Processor::sendMidiEvents(const std::vector<synthLib::SMidiEvent>& _events)
	{
		const juce::ScopedLock lock(getCallbackLock());
		if(!m_engine || !m_device || !m_device->isValid())
			return;
		for(const auto& event : _events)
			deliverMidi(event);
	}

	void Processor::updateSlotNoteState(ChannelSlot& _slot, const synthLib::SMidiEvent& _event)
	{
		if(!_event.sysex.empty())
		{
			if(isResetEvent(_event))
			{
				_slot.noteCounts.fill(0);
				_slot.activeNotes = 0;
				_slot.sustainHeld = false;
			}
			_slot.sleeping = false;
			_slot.silentSamples = 0;
			return;
		}
		const uint8_t status = _event.a & 0xf0;
		if(status == synthLib::M_NOTEON && _event.c > 0)
		{
			const uint8_t note = _event.b & 0x7f;
			if(_slot.noteCounts[note] < 255)
			{
				if(_slot.noteCounts[note] == 0)
					++_slot.activeNotes;
				++_slot.noteCounts[note];
			}
			_slot.sleeping = false;
			_slot.silentSamples = 0;
		}
		else if(status == synthLib::M_NOTEOFF || (status == synthLib::M_NOTEON && _event.c == 0))
		{
			const uint8_t note = _event.b & 0x7f;
			if(_slot.noteCounts[note] > 0)
			{
				--_slot.noteCounts[note];
				if(_slot.noteCounts[note] == 0 && _slot.activeNotes > 0)
					--_slot.activeNotes;
			}
		}
		else if(status == synthLib::M_CONTROLCHANGE)
		{
			const uint8_t cc = _event.b & 0x7f;
			if(cc == synthLib::MC_SUSTAINPEDAL)
			{
				_slot.sustainHeld = _event.c >= 64;
				if(_slot.sustainHeld)
				{
					_slot.sleeping = false;
					_slot.silentSamples = 0;
				}
			}
			else if(cc == synthLib::MC_ALLNOTESOFF || cc == synthLib::MC_ALLSOUNDOFF || cc == 121)
			{
				if(cc != 121)
				{
					_slot.noteCounts.fill(0);
					_slot.activeNotes = 0;
				}
				_slot.sustainHeld = false;
			}
		}
	}

	void Processor::dispatchMidiToEnginesLocked(const synthLib::SMidiEvent& _event)
	{
		if(!m_engine)
			return;
		if(m_separatedChannelMask == 0)
		{
			m_engine->addMidiEvent(_event);
			return;
		}

		if(!_event.sysex.empty() || _event.a >= 0xf0)
		{
			m_engine->addMidiEvent(_event);
			if(!_event.sysex.empty() && isRolandRq1Sysex(_event.sysex))
				return;
			for(int ch = 1; ch < kNumChannelBuses; ++ch)
			{
				if((m_separatedChannelMask & (1u << ch)) == 0 || !m_channelSlots[ch].engine)
					continue;
				m_channelSlots[ch].engine->addMidiEvent(_event);
				updateSlotNoteState(m_channelSlots[ch], _event);
			}
			return;
		}

		const uint8_t ch = _event.a & 0x0f;
		const bool separated = (_event.port == 0) && ch >= 1 && ch < kNumChannelBuses &&
		                       ((m_separatedChannelMask & (1u << ch)) != 0) && m_channelSlots[ch].engine != nullptr;
		if(separated)
		{
			m_channelSlots[ch].engine->addMidiEvent(_event);
			updateSlotNoteState(m_channelSlots[ch], _event);

			// Keep primary state/display/RQ1 readback in sync while suppressing sounding voices on Bus 0.
			const uint8_t status = _event.a & 0xf0;
			if((status == synthLib::M_NOTEON && _event.c > 0) || status == synthLib::M_POLYPRESSURE)
				return;
		}
		m_engine->addMidiEvent(_event);
	}

	void Processor::applyAutoEffectOverridesToEngine(synthLib::Plugin& _engine, const bool _applyReverb,
	                                                 const bool _applyChorus, const bool _reverbOff,
	                                                 const bool _chorusOff) const
	{
		auto pushSysex = [&_engine](const std::vector<uint8_t>& _bytes)
		{
			synthLib::SMidiEvent ev(synthLib::MidiEventSource::Host);
			ev.port = 0;
			ev.sysex.assign(_bytes.begin(), _bytes.end());
			_engine.addMidiEvent(ev);
		};

		if(emu88Lib::mt32::hasLaBoard(m_deviceModel))
		{
			if(_applyReverb)
			{
				const uint8_t val = _reverbOff ? uint8_t{0} : g_mt32DefaultReverbLevel;
				pushSysex(emu88Lib::mt32::dt1(g_mt32ReverbLevel, std::vector<uint8_t>{val}));
			}
			return;
		}
		if(emu88Lib::mt32::isMt32Model(m_deviceModel))
			return;

		if(_applyReverb)
			pushSysex(emu88Lib::gs::dt1(g_gsReverbLevel, _reverbOff ? uint8_t{0} : g_gsDefaultEffectLevel));
		if(_applyChorus)
		{
			pushSysex(emu88Lib::gs::dt1(g_gsChorusLevel, _chorusOff ? uint8_t{0} : g_gsDefaultEffectLevel));
			if(_chorusOff)
			{
				pushSysex(emu88Lib::gs::dt1(g_gsChorusToReverb, uint8_t{0}));
				if(emu88Lib::gs::generation(m_deviceModel) >= emu88Lib::gs::Generation::Sc88)
					pushSysex(emu88Lib::gs::dt1(g_gsChorusToDelay, uint8_t{0}));
			}
		}
	}

	void Processor::applyAutoEffectOverridesLocked(const bool _applyReverb, const bool _applyChorus)
	{
		if(!m_engine || !m_device || !m_device->isValid())
			return;
		const bool revOff = m_autoDisableGlobalReverb.load(std::memory_order_relaxed);
		const bool choOff = m_autoDisableGlobalChorus.load(std::memory_order_relaxed);
		auto emitSysex = [this](const std::vector<uint8_t>& _bytes)
		{
			synthLib::SMidiEvent ev(synthLib::MidiEventSource::Host);
			ev.port = 0;
			ev.sysex.assign(_bytes.begin(), _bytes.end());
			dispatchMidiToEnginesLocked(ev);
			m_partState.process(ev);
			if(m_laDialect)
				m_laState.process(ev);
		};

		if(emu88Lib::mt32::hasLaBoard(m_deviceModel))
		{
			if(_applyReverb)
			{
				const uint8_t val = revOff ? uint8_t{0} : g_mt32DefaultReverbLevel;
				emitSysex(emu88Lib::mt32::dt1(g_mt32ReverbLevel, std::vector<uint8_t>{val}));
			}
			return;
		}
		if(emu88Lib::mt32::isMt32Model(m_deviceModel))
			return;

		if(_applyReverb)
			emitSysex(emu88Lib::gs::dt1(g_gsReverbLevel, revOff ? uint8_t{0} : g_gsDefaultEffectLevel));
		if(_applyChorus)
		{
			emitSysex(emu88Lib::gs::dt1(g_gsChorusLevel, choOff ? uint8_t{0} : g_gsDefaultEffectLevel));
			if(choOff)
			{
				emitSysex(emu88Lib::gs::dt1(g_gsChorusToReverb, uint8_t{0}));
				if(emu88Lib::gs::generation(m_deviceModel) >= emu88Lib::gs::Generation::Sc88)
					emitSysex(emu88Lib::gs::dt1(g_gsChorusToDelay, uint8_t{0}));
			}
		}
	}

	void Processor::deliverMidi(const synthLib::SMidiEvent& _event)
	{
		const bool disableRev = m_autoDisableGlobalReverb.load(std::memory_order_relaxed);
		const bool disableCho = m_autoDisableGlobalChorus.load(std::memory_order_relaxed);

		if(_event.sysex.empty() || (!disableRev && !disableCho))
		{
			dispatchMidiToEnginesLocked(_event);
			m_partState.process(_event);
			if(m_laDialect)
				m_laState.process(_event);
			// The boards have one MIDI IN, which every port reaches
			if(m_listenerActivity && _event.sysex.empty())
				m_laActivity.process(_event.a, 0);
			return;
		}

		synthLib::SMidiEvent event = _event;
		bool reassertRev = false;
		bool reassertCho = false;
		auto& s = event.sysex;
		const size_t sz = s.size();

		if(m_laDialect)
		{
			if(emu88Lib::mt32::hasLaBoard(m_deviceModel))
			{
				emu88Lib::mt32::Dt1 mtDt1;
				if(emu88Lib::mt32::parseDt1(s.data(), sz, mtDt1))
				{
					if(((mtDt1.address >> 16) & 0x7f) == 0x7f)
					{
						reassertRev = disableRev;
					}
					else if(disableRev)
					{
						const uint32_t startLin = emu88Lib::mt32::toLinear(mtDt1.address);
						const uint32_t targetLin = emu88Lib::mt32::toLinear(g_mt32ReverbLevel);
						if(targetLin >= startLin && targetLin < startLin + mtDt1.size && 8 + (targetLin - startLin) < sz - 2)
						{
							s[8 + (targetLin - startLin)] = 0;
							s[sz - 2] = emu88Lib::gs::checksum(s.data() + 5, sz - 7);
						}
					}
				}
			}
		}
		else
		{
			if(sz == 6 && s[0] == 0xf0 && s[1] == 0x7e && s[3] == 0x09 && (s[4] == 0x01 || s[4] == 0x03))
			{
				reassertRev = disableRev;
				reassertCho = disableCho;
			}
			else if(sz >= 12 && s[0] == 0xf0 && s[1] == 0x7f && s[3] == 0x04 && s[4] == 0x05)
			{
				reassertRev = disableRev;
				reassertCho = disableCho;
			}
			else
			{
				emu88Lib::gs::Dt1 gsDt1;
				if(emu88Lib::gs::parseDt1(s.data(), sz, gsDt1))
				{
					if((gsDt1.address == emu88Lib::gs::g_gsReset && gsDt1.size >= 1 && gsDt1.data[0] == 0x00) ||
					   gsDt1.address == emu88Lib::gs::g_systemModeSet)
					{
						reassertRev = disableRev;
						reassertCho = disableCho;
					}
					else
					{
						bool checksumDirty = false;
						for(size_t i = 0; i < gsDt1.size && (8 + i) < (sz - 2); ++i)
						{
							const uint32_t addr = emu88Lib::gs::addressAdd(gsDt1.address, static_cast<uint32_t>(i));
							const uint8_t high = static_cast<uint8_t>((addr >> 16) & 0x7f);
							const uint32_t low16 = addr & 0xffffu;
							if(high != 0x40 && high != 0x50)
								continue;
							if(disableRev && low16 == (g_gsReverbMacro & 0xffffu))
								reassertRev = true;
							else if(disableRev && low16 == (g_gsReverbLevel & 0xffffu))
							{
								s[8 + i] = 0;
								checksumDirty = true;
							}
							else if(disableCho && low16 == (g_gsChorusMacro & 0xffffu))
								reassertCho = true;
							else if(disableCho && (low16 == (g_gsChorusLevel & 0xffffu) ||
							                       low16 == (g_gsChorusToReverb & 0xffffu) ||
							                       low16 == (g_gsChorusToDelay & 0xffffu)))
							{
								s[8 + i] = 0;
								checksumDirty = true;
							}
						}
						if(checksumDirty)
							s[sz - 2] = emu88Lib::gs::checksum(s.data() + 5, sz - 7);
					}
				}
			}
		}

		dispatchMidiToEnginesLocked(event);
		m_partState.process(event);
		if(m_laDialect)
			m_laState.process(event);

		if(reassertRev || reassertCho)
		{
			auto emitFollowUp = [this, offset = event.offset](const std::vector<uint8_t>& _bytes)
			{
				synthLib::SMidiEvent ev(synthLib::MidiEventSource::Host);
				ev.port = 0;
				ev.offset = offset;
				ev.sysex.assign(_bytes.begin(), _bytes.end());
				dispatchMidiToEnginesLocked(ev);
				m_partState.process(ev);
				if(m_laDialect)
					m_laState.process(ev);
			};

			if(m_laDialect)
			{
				if(reassertRev)
					emitFollowUp(emu88Lib::mt32::dt1(g_mt32ReverbLevel, std::vector<uint8_t>{0}));
			}
			else
			{
				if(reassertRev)
					emitFollowUp(emu88Lib::gs::dt1(g_gsReverbLevel, uint8_t{0}));
				if(reassertCho)
				{
					emitFollowUp(emu88Lib::gs::dt1(g_gsChorusLevel, uint8_t{0}));
					emitFollowUp(emu88Lib::gs::dt1(g_gsChorusToReverb, uint8_t{0}));
					if(emu88Lib::gs::generation(m_deviceModel) >= emu88Lib::gs::Generation::Sc88)
						emitFollowUp(emu88Lib::gs::dt1(g_gsChorusToDelay, uint8_t{0}));
				}
			}
		}
	}

	void Processor::setPartActivityEnabled(const bool _enabled)
	{
		m_partState.setActivityEnabled(_enabled);
		m_laActivity.setEnabled(_enabled);
	}

	uint8_t Processor::midiPortCount() const
	{
		// One logical port per part group: two on the SC-88/VL/Pro, four on the
		// SC-8850 (USB cables A-D), one on the SC-55mk2.
		return std::max<uint8_t>(1, emu88Lib::getDeviceProfile(m_deviceModel).groupCount);
	}

	void Processor::sendSystemExclusive(const std::vector<uint8_t>& _bytes)
	{
		const auto portCount = midiPortCount();
		std::vector<synthLib::SMidiEvent> events;
		events.reserve(portCount);
		for(uint8_t port = 0; port < portCount; ++port)
		{
			auto& event = events.emplace_back(synthLib::MidiEventSource::Host);
			event.sysex.assign(_bytes.begin(), _bytes.end());
			event.port = port;
		}
		sendMidiEvents(events);
	}

	void Processor::sendGmReset()
	{
		sendSystemExclusive({0xf0, 0x7e, 0x7f, 0x09, 0x01, 0xf7});
	}

	void Processor::sendGm2Reset()
	{
		sendSystemExclusive({0xf0, 0x7e, 0x7f, 0x09, 0x03, 0xf7});
	}

	void Processor::sendGsReset()
	{
		sendSystemExclusive({synthLib::midi::kGsResetSysex.begin(), synthLib::midi::kGsResetSysex.end()});
	}

	void Processor::sendRolandLaReset()
	{
		sendSystemExclusive({synthLib::midi::kRolandLaResetSysex.begin(), synthLib::midi::kRolandLaResetSysex.end()});
	}

	void Processor::sendDeviceReset()
	{
		sendSystemExclusive(emu88Lib::deviceResetSysex(m_deviceModel));
	}

	void Processor::sendAllNotesOff()
	{
		const auto portCount = midiPortCount();
		std::vector<synthLib::SMidiEvent> events;
		events.reserve(static_cast<size_t>(portCount) * 32);
		for(uint8_t port = 0; port < portCount; ++port)
			for(uint8_t channel = 0; channel < 16; ++channel)
				for(const auto controller : {synthLib::MC_SUSTAINPEDAL, synthLib::MC_ALLNOTESOFF})
				{
					auto& event = events.emplace_back(synthLib::MidiEventSource::Host,
						static_cast<uint8_t>(synthLib::M_CONTROLCHANGE | channel), controller, 0);
					event.port = port;
				}
		sendMidiEvents(events);
	}

	void Processor::prepareToPlay(const double _sampleRate, const int _maximumBlockSize)
	{
		if(_sampleRate <= 0.0)
			return;
		m_outputLimiter.prepare(_sampleRate);
		for(auto& collector : m_liveMidi)
			collector.reset(_sampleRate);
		if(_maximumBlockSize > 0)
		{
			m_scratchLeft.resize(static_cast<size_t>(_maximumBlockSize), 0.0f);
			m_scratchRight.resize(static_cast<size_t>(_maximumBlockSize), 0.0f);
		}
		if(!m_engine)
			return;
		m_engine->setHostSamplerate(static_cast<float>(_sampleRate), 0.0f);
		if(_maximumBlockSize > 0)
			m_engine->setBlockSize(static_cast<uint32_t>(_maximumBlockSize));
		m_engine->setResamplerMode(resamplerMode());

		{
			const juce::ScopedLock lock(getCallbackLock());
			for(int ch = 1; ch < kNumChannelBuses; ++ch)
			{
				auto& slot = m_channelSlots[ch];
				slot.limiter.prepare(_sampleRate);
				if(!slot.engine)
					continue;
				slot.engine->setHostSamplerate(static_cast<float>(_sampleRate), 0.0f);
				if(_maximumBlockSize > 0)
					slot.engine->setBlockSize(static_cast<uint32_t>(_maximumBlockSize));
				slot.engine->setResamplerMode(resamplerMode());
			}
		}

		syncChannelEngines(false);
	}

	bool Processor::isOutputBusEnabled(const int _busIndex) const
	{
		if(_busIndex < 0 || _busIndex >= getBusCount(false))
			return false;
		const auto* bus = getBus(false, _busIndex);
		return bus != nullptr && bus->isEnabled();
	}

	void Processor::setSeparateChannelOutputs(const bool _enabled, const bool _async)
	{
		const bool enabled = !isStandalone() && _enabled;
		m_separateChannelOutputs.store(enabled, std::memory_order_release);
		m_config->setValue(g_separateChannelOutputsKey, enabled);
		m_config->saveIfNeeded();
		if(_async)
			scheduleChannelEngineSync();
		else
			syncChannelEngines(true);
	}

	Processor::ChannelRoutingStatus Processor::channelRoutingStatus() const
	{
		ChannelRoutingStatus status;
		status.enabled = m_separateChannelOutputs.load(std::memory_order_acquire);
		status.syncing = m_channelSyncing.load(std::memory_order_acquire);
		status.poweredOn = m_poweredOnAtomic.load(std::memory_order_acquire);
		status.validRom = m_hasValidRomAtomic.load(std::memory_order_acquire);
		status.activeChannelMask = m_separatedChannelMaskAtomic.load(std::memory_order_acquire);
		status.failedChannelMask = m_failedChannelMaskAtomic.load(std::memory_order_acquire);
		uint16_t auxMask = 0;
		for(int ch = 1; ch < kNumChannelBuses; ++ch)
			if(isOutputBusEnabled(ch))
				auxMask |= static_cast<uint16_t>(1u << ch);
		status.enabledAuxBusMask = auxMask;
		return status;
	}

	void Processor::scheduleChannelEngineSync()
	{
		std::unique_lock<std::mutex> lock(m_channelSyncQueueMutex);
		if(m_channelSyncStop)
			return;
		m_channelSyncRequested = true;
		m_channelSyncing.store(true, std::memory_order_release);
		if(!m_channelSyncThread.joinable())
		{
			m_channelSyncThread = std::thread([this]
			{
				for(;;)
				{
					{
						std::unique_lock<std::mutex> qLock(m_channelSyncQueueMutex);
						m_channelSyncCv.wait(qLock, [this] { return m_channelSyncStop || m_channelSyncRequested; });
						if(m_channelSyncStop)
						{
							m_channelSyncing.store(false, std::memory_order_release);
							return;
						}
						m_channelSyncRequested = false;
					}
					syncChannelEngines(true);
					{
						std::unique_lock<std::mutex> qLock(m_channelSyncQueueMutex);
						if(!m_channelSyncRequested)
							m_channelSyncing.store(false, std::memory_order_release);
					}
				}
			});
		}
		lock.unlock();
		m_channelSyncCv.notify_one();
	}

	void Processor::stopChannelEngineSyncThread()
	{
		m_channelSyncStopAtomic.store(true, std::memory_order_release);
		{
			std::lock_guard<std::mutex> lock(m_channelSyncQueueMutex);
			m_channelSyncStop = true;
		}
		m_channelSyncCv.notify_all();
		if(m_channelSyncThread.joinable())
			m_channelSyncThread.join();
		m_channelSyncing.store(false, std::memory_order_release);
	}

	void Processor::setAutoDisableGlobalReverb(const bool _enabled)
	{
		m_autoDisableGlobalReverb.store(_enabled, std::memory_order_relaxed);
		if(m_autoDisableReverbParam && m_autoDisableReverbParam->get() != _enabled)
			*m_autoDisableReverbParam = _enabled;
		m_config->setValue(g_autoDisableGlobalReverbKey, _enabled);
		m_config->saveIfNeeded();

		const juce::ScopedLock lock(getCallbackLock());
		m_appliedAutoDisableReverb = _enabled;
		applyAutoEffectOverridesLocked(true, false);
	}

	void Processor::setAutoDisableGlobalChorus(const bool _enabled)
	{
		m_autoDisableGlobalChorus.store(_enabled, std::memory_order_relaxed);
		if(m_autoDisableChorusParam && m_autoDisableChorusParam->get() != _enabled)
			*m_autoDisableChorusParam = _enabled;
		m_config->setValue(g_autoDisableGlobalChorusKey, _enabled);
		m_config->saveIfNeeded();

		const juce::ScopedLock lock(getCallbackLock());
		m_appliedAutoDisableChorus = _enabled;
		applyAutoEffectOverridesLocked(false, true);
	}

	void Processor::syncChannelSlotFromPartState(const uint8_t _channel, synthLib::Plugin& _engine) const
	{
		if(m_laDialect)
		{
			for(const auto& bytes : m_laState.createRestore())
			{
				synthLib::SMidiEvent ev(synthLib::MidiEventSource::Host);
				ev.port = 0;
				ev.sysex.assign(bytes.begin(), bytes.end());
				_engine.addMidiEvent(ev);
			}
			return;
		}
		if(!emu88Lib::gs::isPartEditorModel(m_deviceModel))
			return;

		const auto setup = m_partState.setup();
		const auto def = emu88Lib::gs::createDefaultSetup(m_deviceModel);
		const auto& globals = emu88Lib::gs::globalParams();
		const auto& pParams = emu88Lib::gs::partParams();
		const bool disableRev = m_autoDisableGlobalReverb.load(std::memory_order_relaxed);
		const bool disableCho = m_autoDisableGlobalChorus.load(std::memory_order_relaxed);

		auto pushSysex = [&_engine](const std::vector<uint8_t>& _bytes)
		{
			synthLib::SMidiEvent ev(synthLib::MidiEventSource::Host);
			ev.port = 0;
			ev.sysex.assign(_bytes.begin(), _bytes.end());
			_engine.addMidiEvent(ev);
		};
		auto pushChannelMsg = [&_engine](const uint8_t _status, const uint8_t _d1, const uint8_t _d2)
		{
			synthLib::SMidiEvent ev(synthLib::MidiEventSource::Host, _status, _d1, _d2);
			ev.port = 0;
			_engine.addMidiEvent(ev);
		};

		// Macros and EfxType first because selecting them resets related parameters.
		for(size_t i = 0; i < globals.size() && i < setup.globals.size(); ++i)
		{
			const auto& g = globals[i];
			if(!emu88Lib::gs::isAvailable(g, m_deviceModel))
				continue;
			const uint16_t val = setup.globals[i];
			if(val == g.def)
				continue;
			if(g.address != g_gsReverbMacro && g.address != g_gsChorusMacro &&
			   g.address != 0x400150 && g.address != emu88Lib::gs::g_efxTypeAddress)
				continue;
			if(g.size == 2)
				pushSysex(emu88Lib::gs::dt1(g.address, std::vector<uint8_t>{static_cast<uint8_t>((val >> 8) & 0x7f), static_cast<uint8_t>(val & 0x7f)}));
			else
				pushSysex(emu88Lib::gs::dt1(g.address, static_cast<uint8_t>(val & 0x7f)));
		}

		for(size_t i = 0; i < globals.size() && i < setup.globals.size(); ++i)
		{
			const auto& g = globals[i];
			if(!emu88Lib::gs::isAvailable(g, m_deviceModel))
				continue;
			const uint16_t val = setup.globals[i];
			if(val == g.def)
				continue;
			if(g.address == g_gsReverbMacro || g.address == g_gsChorusMacro ||
			   g.address == 0x400150 || g.address == emu88Lib::gs::g_efxTypeAddress)
				continue;
			if(disableRev && g.address == g_gsReverbLevel)
				continue;
			if(disableCho && (g.address == g_gsChorusLevel || g.address == g_gsChorusToReverb || g.address == g_gsChorusToDelay))
				continue;
			if(g.size == 4)
			{
				pushSysex(emu88Lib::gs::dt1(g.address, std::vector<uint8_t>{
					static_cast<uint8_t>((val >> 12) & 0x0f), static_cast<uint8_t>((val >> 8) & 0x0f),
					static_cast<uint8_t>((val >> 4) & 0x0f), static_cast<uint8_t>(val & 0x0f)}));
			}
			else if(g.size == 2)
			{
				pushSysex(emu88Lib::gs::dt1(g.address, std::vector<uint8_t>{
					static_cast<uint8_t>((val >> 8) & 0x7f), static_cast<uint8_t>(val & 0x7f)}));
			}
			else
			{
				pushSysex(emu88Lib::gs::dt1(g.address, static_cast<uint8_t>(val & 0x7f)));
			}
		}

		const size_t partCount = std::min<size_t>({setup.parts.size(), def.parts.size(), emu88Lib::gs::g_partsPerGroup});
		for(size_t partIdx = 0; partIdx < partCount; ++partIdx)
		{
			const auto& p = setup.parts[partIdx];
			const auto& defP = def.parts[partIdx];
			if(p.rxChannel != _channel && partIdx != _channel)
				continue;

			const uint8_t part = static_cast<uint8_t>(partIdx);
			if(p.rxChannel != defP.rxChannel)
				pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partAddress(part, emu88Lib::gs::PartParam::RxChannel), p.rxChannel));
			if(p.rxNoteMessage != defP.rxNoteMessage)
				pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partAddress(part, emu88Lib::gs::PartParam::RxNoteMessage), p.rxNoteMessage));
			if(p.rxChannel != _channel)
				continue;

			if(p.useForRhythm != defP.useForRhythm)
				pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partAddress(part, emu88Lib::gs::PartParam::UseForRhythm), p.useForRhythm));
			if(emu88Lib::gs::hasRxBankSelect(m_deviceModel) && p.rxBankSelect != defP.rxBankSelect)
				pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partAddress(part, emu88Lib::gs::PartParam::RxBankSelect), p.rxBankSelect));
			if(emu88Lib::gs::hasKeepTone(m_deviceModel) && p.keepTone != defP.keepTone)
				pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partAddress(part, emu88Lib::gs::PartParam::KeepTone), p.keepTone));
			if(emu88Lib::gs::hasToneMaps(m_deviceModel) && p.toneMap0 != defP.toneMap0)
				pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partAddress(part, emu88Lib::gs::PartMapParam::ToneMap0), p.toneMap0));

			if(p.bankMsb != defP.bankMsb || p.program != defP.program || p.toneMap != defP.toneMap)
			{
				if(p.rxChannel < 16)
				{
					pushChannelMsg(static_cast<uint8_t>(synthLib::M_CONTROLCHANGE | p.rxChannel), synthLib::MC_BANKSELECTMSB, p.bankMsb);
					if(emu88Lib::gs::hasToneMaps(m_deviceModel))
						pushChannelMsg(static_cast<uint8_t>(synthLib::M_CONTROLCHANGE | p.rxChannel), 32, p.toneMap);
					pushChannelMsg(static_cast<uint8_t>(synthLib::M_PROGRAMCHANGE | p.rxChannel), p.program, 0);
				}
				else
				{
					if(emu88Lib::gs::hasToneMaps(m_deviceModel) && p.toneMap != defP.toneMap)
						pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partAddress(part, emu88Lib::gs::PartMapParam::ToneMap), p.toneMap));
					pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partAddress(part, emu88Lib::gs::PartParam::ToneNumber),
						std::vector<uint8_t>{p.bankMsb, p.program}));
				}
			}

			for(size_t idx = 0; idx < pParams.size(); ++idx)
			{
				const auto& pp = pParams[idx];
				if(!emu88Lib::gs::isAvailable(pp, m_deviceModel))
					continue;
				const uint16_t val = p.value(idx);
				if(val == defP.value(idx))
					continue;
				if(pp.cc != 0xff && p.rxChannel < 16)
				{
					pushChannelMsg(static_cast<uint8_t>(synthLib::M_CONTROLCHANGE | p.rxChannel), pp.cc, static_cast<uint8_t>(val & 0x7f));
				}
				else if(emu88Lib::gs::hasAddress(pp, m_deviceModel))
				{
					if(pp.size == 2)
					{
						pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partParamAddress(part, pp),
							std::vector<uint8_t>{static_cast<uint8_t>(val & 0x7f), p.fineTuneLsb}));
					}
					else
					{
						pushSysex(emu88Lib::gs::dt1(emu88Lib::gs::partParamAddress(part, pp), static_cast<uint8_t>(val & 0x7f)));
					}
				}
				else if(pp.rpn != 0xff && p.rxChannel < 16)
				{
					pushChannelMsg(static_cast<uint8_t>(synthLib::M_CONTROLCHANGE | p.rxChannel), 101, 0);
					pushChannelMsg(static_cast<uint8_t>(synthLib::M_CONTROLCHANGE | p.rxChannel), 100, pp.rpn);
					pushChannelMsg(static_cast<uint8_t>(synthLib::M_CONTROLCHANGE | p.rxChannel), 6, static_cast<uint8_t>(val & 0x7f));
				}
			}
		}
	}

	void Processor::clearChannelEngines()
	{
		std::lock_guard<std::mutex> syncLock(m_channelSyncMutex);
		std::array<ChannelSlot, kNumChannelBuses> oldSlots;
		std::unique_ptr<ChannelWorkerPool> oldPool;
		{
			const juce::ScopedLock lock(getCallbackLock());
			m_separatedChannelMask = 0;
			m_separatedChannelMaskAtomic.store(0, std::memory_order_release);
			m_failedChannelMaskAtomic.store(0, std::memory_order_release);
			oldPool = std::move(m_workerPool);
			for(int ch = 1; ch < kNumChannelBuses; ++ch)
			{
				oldSlots[ch].engine = std::move(m_channelSlots[ch].engine);
				oldSlots[ch].device = std::move(m_channelSlots[ch].device);
				m_channelSlots[ch].noteCounts.fill(0);
				m_channelSlots[ch].activeNotes = 0;
				m_channelSlots[ch].sustainHeld = false;
				m_channelSlots[ch].sleeping = false;
				m_channelSlots[ch].silentSamples = 0;
			}
		}
		for(auto& slot : oldSlots)
		{
			slot.engine.reset();
			slot.device.reset();
		}
		oldPool.reset();
	}

	void Processor::syncChannelEngines(const bool _suspendAudio)
	{
		std::lock_guard<std::mutex> syncLock(m_channelSyncMutex);
		if(m_channelSyncStopAtomic.load(std::memory_order_acquire))
			return;

		const bool wantAny = !isStandalone() &&
		                     m_separateChannelOutputs.load(std::memory_order_acquire);

		emu88Lib::DeviceModel model = m_deviceModel;
		emu88Lib::AnalogOutputMode aMode = emu88Lib::AnalogOutputMode::Off;
		emu88Lib::BootOptions boot;
		std::vector<uint8_t> pcmCardCopy;
		std::vector<uint8_t> styleCardCopy;
		uint32_t expectedGeneration = 0;
		bool desired[kNumChannelBuses]{};
		std::vector<int> channelsToBuild;
		bool needNewPool = false;
		{
			const juce::ScopedLock lock(getCallbackLock());
			expectedGeneration = m_deviceGeneration;
			model = m_deviceModel;
			aMode = m_analogOutputMode;
			boot = m_bootOptions;
			const bool validMain = m_engine && m_device && m_device->isValid();
			bool anyDesired = false;
			for(int ch = 1; ch < kNumChannelBuses; ++ch)
			{
				desired[ch] = wantAny && validMain && isOutputBusEnabled(ch);
				if(desired[ch])
				{
					anyDesired = true;
					if(!m_channelSlots[ch].engine || !m_channelSlots[ch].device || m_channelSlots[ch].model != model)
						channelsToBuild.push_back(ch);
				}
			}
			needNewPool = anyDesired && !m_workerPool;
			if(!channelsToBuild.empty())
			{
				pcmCardCopy = m_pcmCard;
				styleCardCopy = m_styleCard;
			}
		}

		std::unique_ptr<ChannelWorkerPool> newPool;
		if(needNewPool)
		{
			const size_t hw = std::clamp<size_t>(std::thread::hardware_concurrency(), 2, 8);
			newPool = std::make_unique<ChannelWorkerPool>(hw - 1);
		}

		struct BuiltSlot
		{
			int channel = 0;
			ChannelSlot slot;
		};
		std::vector<BuiltSlot> built(channelsToBuild.size());
		if(!channelsToBuild.empty())
		{
			(void)emu88Lib::RomLoader::scan();
			const auto devParams = createDeviceParams(model);
			const double sr = getSampleRate() > 0.0 ? getSampleRate() : 44100.0;
			const int bs = getBlockSize() > 0 ? getBlockSize() : 512;
			const auto rMode = resamplerMode();
			const bool revOff = m_autoDisableGlobalReverb.load(std::memory_order_relaxed);
			const bool choOff = m_autoDisableGlobalChorus.load(std::memory_order_relaxed);

			std::atomic<size_t> nextBuild{0};
			const size_t threadCount = std::min<size_t>(
				channelsToBuild.size(),
				std::max<size_t>(1, std::thread::hardware_concurrency()));

			auto worker = [&]()
			{
				for(;;)
				{
					if(m_channelSyncStopAtomic.load(std::memory_order_acquire))
						break;
					const size_t idx = nextBuild.fetch_add(1, std::memory_order_relaxed);
					if(idx >= channelsToBuild.size())
						break;
					const int ch = channelsToBuild[idx];
					auto dev = std::make_unique<emu88Lib::HardwareDevice>(devParams, boot, pcmCardCopy, styleCardCopy);
					dev->setAnalogOutputMode(aMode);
					auto eng = std::make_unique<synthLib::Plugin>(dev.get(), [](synthLib::Device*) { return nullptr; });
					eng->setMidiClockEnabled(false);
					eng->setLatencyBlocks(0);
					eng->setHostSamplerate(static_cast<float>(sr), 0.0f);
					eng->setBlockSize(static_cast<uint32_t>(bs));
					eng->setResamplerMode(rMode);

					syncChannelSlotFromPartState(static_cast<uint8_t>(ch), *eng);
					if(revOff || choOff)
						applyAutoEffectOverridesToEngine(*eng, revOff, choOff, revOff, choOff);

					built[idx].channel = ch;
					built[idx].slot.model = model;
					built[idx].slot.limiter.prepare(sr);
					built[idx].slot.device = std::move(dev);
					built[idx].slot.engine = std::move(eng);
				}
			};

			std::vector<std::thread> builders;
			builders.reserve(threadCount > 0 ? threadCount - 1 : 0);
			for(size_t t = 1; t < threadCount; ++t)
				builders.emplace_back(worker);
			worker();
			for(auto& t : builders)
			{
				if(t.joinable())
					t.join();
			}
		}

		std::array<ChannelSlot, kNumChannelBuses> oldSlots;
		std::unique_ptr<ChannelWorkerPool> oldPool;
		uint16_t newMask = 0;
		uint16_t newFailedMask = 0;

		if(_suspendAudio)
			suspendProcessing(true);
		{
			const juce::ScopedLock lock(getCallbackLock());
			if(expectedGeneration == m_deviceGeneration && !m_channelSyncStopAtomic.load(std::memory_order_acquire))
			{
				const bool stillWanted = !isStandalone() &&
				                         m_separateChannelOutputs.load(std::memory_order_acquire) &&
				                         m_engine && m_device && m_device->isValid();
				for(int ch = 1; ch < kNumChannelBuses; ++ch)
					desired[ch] = stillWanted && isOutputBusEnabled(ch);

				for(auto& item : built)
				{
					const int ch = item.channel;
					if(ch <= 0 || ch >= kNumChannelBuses || !desired[ch])
						continue;
					if(item.slot.device && item.slot.device->isValid())
					{
						oldSlots[ch].engine = std::move(m_channelSlots[ch].engine);
						oldSlots[ch].device = std::move(m_channelSlots[ch].device);
						m_channelSlots[ch] = std::move(item.slot);
					}
					else
					{
						newFailedMask |= static_cast<uint16_t>(1u << ch);
					}
				}
				for(int ch = 1; ch < kNumChannelBuses; ++ch)
				{
					if(!desired[ch])
					{
						oldSlots[ch].engine = std::move(m_channelSlots[ch].engine);
						oldSlots[ch].device = std::move(m_channelSlots[ch].device);
						m_channelSlots[ch].noteCounts.fill(0);
						m_channelSlots[ch].activeNotes = 0;
						m_channelSlots[ch].sustainHeld = false;
						m_channelSlots[ch].sleeping = false;
						m_channelSlots[ch].silentSamples = 0;
					}
					else if(m_channelSlots[ch].engine && m_channelSlots[ch].device && m_channelSlots[ch].device->isValid())
					{
						newMask |= static_cast<uint16_t>(1u << ch);
					}
					else
					{
						newFailedMask |= static_cast<uint16_t>(1u << ch);
					}
				}
				m_separatedChannelMask = newMask;
				m_separatedChannelMaskAtomic.store(newMask, std::memory_order_release);
				m_failedChannelMaskAtomic.store(newFailedMask, std::memory_order_release);
				if(newMask != 0 && !m_workerPool && newPool)
					m_workerPool = std::move(newPool);
				else if(newMask == 0 && m_workerPool)
					oldPool = std::move(m_workerPool);
			}
		}

		if(_suspendAudio)
			suspendProcessing(false);

		newPool.reset();
		oldPool.reset();
		for(auto& item : built)
		{
			item.slot.engine.reset();
			item.slot.device.reset();
		}
		for(auto& slot : oldSlots)
		{
			slot.engine.reset();
			slot.device.reset();
		}
	}

	void Processor::setOutputLimiterEnabled(bool enabled)
	{
		m_limiterEnabled.store(enabled, std::memory_order_relaxed);
		if(m_limiterParam && m_limiterParam->get() != enabled)
			*m_limiterParam = enabled;
		m_config->setValue("outputLimiter", enabled);
		m_config->saveIfNeeded();
	}

	void Processor::setOutputGain(const float _gain)
	{
		const auto gain = std::clamp(_gain, kMinimumOutputGain, kMaximumOutputGain);
		m_outputGain.store(gain, std::memory_order_relaxed);
		if(m_outputGainParam && std::abs(m_outputGainParam->get() - gain) > 1e-6f)
			*m_outputGainParam = gain;
		// The knob emits a change per pixel of a drag. PropertiesFile coalesces
		// these on its own save timer, so this must not saveIfNeeded() itself.
		m_config->setValue(g_outputGainKey, gain);
	}

	synthLib::Resampler::Mode Processor::resamplerMode() const
	{
		return static_cast<synthLib::Resampler::Mode>(m_resamplerMode.load(std::memory_order_relaxed));
	}

	void Processor::setResamplerMode(const synthLib::Resampler::Mode _mode)
	{
		if(_mode < synthLib::Resampler::Mode::Legacy || _mode >= synthLib::Resampler::Mode::Count)
			return;
		m_resamplerMode.store(static_cast<int>(_mode), std::memory_order_relaxed);
		{
			const juce::ScopedLock lock(getCallbackLock());
			if(m_engine)
				m_engine->setResamplerMode(_mode);
			for(int ch = 1; ch < kNumChannelBuses; ++ch)
				if(m_channelSlots[ch].engine)
					m_channelSlots[ch].engine->setResamplerMode(_mode);
		}
		m_config->setValue("resamplerMode", static_cast<int>(_mode));
		m_config->saveIfNeeded();
	}

	void Processor::setAnalogOutputMode(const emu88Lib::AnalogOutputMode _mode)
	{
		if(!emu88Lib::isAnalogOutputModeValue(static_cast<uint32_t>(_mode)))
			return;
		m_analogOutputMode = _mode;
		m_config->setValue("analogOutputMode", static_cast<int>(_mode));
		m_config->saveIfNeeded();

		// A model that oversamples changes the device rate. The board and the engine's
		// resampler switch together, between two audio callbacks.
		const juce::ScopedLock lock(getCallbackLock());
		if(!m_device || !m_engine)
			return;
		m_device->setAnalogOutputMode(_mode);
		if(getSampleRate() > 0.0)
			m_engine->setPreferredDeviceSamplerate(0.0f);
		for(int ch = 1; ch < kNumChannelBuses; ++ch)
		{
			auto& slot = m_channelSlots[ch];
			if(slot.device && slot.engine)
			{
				slot.device->setAnalogOutputMode(_mode);
				if(getSampleRate() > 0.0)
					slot.engine->setPreferredDeviceSamplerate(0.0f);
			}
		}
	}

	void Processor::setPortMidiEnabled(const bool _enabled)
	{
		if(!jucePlayer::PortMidiBridge::virtualPortsSupported())
			return;
		m_portMidiEnabled.store(_enabled, std::memory_order_release);
		if(m_portMidiBridge)
			m_portMidiBridge->setEnabled(_enabled);
		m_config->setValue("portMidiEnabled", _enabled);
		m_config->saveIfNeeded();
	}

	std::unique_ptr<juce::PropertiesFile> Processor::takeConfigOwnership()
	{
		return std::move(m_ownedConfig);
	}

	void Processor::useConfig(juce::PropertiesFile& _config)
	{
		m_ownedConfig.reset();
		m_config = &_config;
	}

	bool Processor::isBusesLayoutSupported(const BusesLayout& _layouts) const
	{
		for(const auto& inBus : _layouts.inputBuses)
			if(!inBus.isDisabled())
				return false;
		if(_layouts.outputBuses.isEmpty() || _layouts.outputBuses.size() > kNumChannelBuses)
			return false;
		if(_layouts.outputBuses[0] != juce::AudioChannelSet::stereo())
			return false;
		for(int i = 1; i < _layouts.outputBuses.size(); ++i)
		{
			const auto& bus = _layouts.outputBuses.getReference(i);
			if(!bus.isDisabled() && bus != juce::AudioChannelSet::stereo())
				return false;
		}
		return true;
	}

	void Processor::handleAsyncUpdate()
	{
		const juce::ScopedLock lock(getCallbackLock());
		if(m_engine) m_engine->applyPendingDeviceSamplerate();
		for(int ch = 1; ch < kNumChannelBuses; ++ch)
			if(m_channelSlots[ch].engine)
				m_channelSlots[ch].engine->applyPendingDeviceSamplerate();
	}

	void Processor::addLiveMidi(const juce::MidiMessage& _message, const uint8_t _groups)
	{
		for(uint8_t group = 0; group < m_liveMidi.size(); ++group)
			if(_groups & (1u << group))
				m_liveMidi[group].addMessageToQueue(_message);
	}

	void Processor::addMidiBuffer(const juce::MidiBuffer& _midi, const uint8_t _port, const synthLib::MidiEventSource _source)
	{
		jucePlayer::forEachMidiEvent(_midi, _port, _source,
			[this](synthLib::SMidiEvent event) { deliverMidi(event); });
	}

	void Processor::takeLiveMidi(const int _samples, const bool _deliver)
	{
		if(_samples <= 0)
			return;
		// A device with fewer part groups drops the others, as it does for the virtual ports.
		const auto groups = _deliver ? midiPortCount() : uint8_t{0};
		for(uint8_t group = 0; group < m_liveMidi.size(); ++group)
		{
			m_liveMidiBlock.clear();
			m_liveMidi[group].removeNextBlockOfMessages(m_liveMidiBlock, _samples);
			if(group < groups)
				addMidiBuffer(m_liveMidiBlock, group, synthLib::MidiEventSource::Physical);
		}
		m_liveMidiBlock.clear();
	}

	void Processor::getStateInformation(juce::MemoryBlock& _destination)
	{
		juce::XmlElement xml("Emu88PlayerState");
		xml.setAttribute("version", 3);
		xml.setAttribute("deviceModel", deviceId(m_deviceModel));
		xml.setAttribute("deviceModelId", static_cast<int>(m_deviceModel));
		xml.setAttribute("poweredOn", isPoweredOn());
		xml.setAttribute("outputGain", static_cast<double>(outputGain()));
		xml.setAttribute("outputLimiter", outputLimiterEnabled());
		xml.setAttribute("resamplerMode", static_cast<int>(resamplerMode()));
		xml.setAttribute("analogOutputMode", static_cast<int>(analogOutputMode()));
		xml.setAttribute("reverseOutputChannels", m_reverseOutputChannels.load());
		xml.setAttribute("separateChannelOutputs", m_separateChannelOutputs.load(std::memory_order_acquire));
		xml.setAttribute("autoDisableGlobalReverb", autoDisableGlobalReverb());
		xml.setAttribute("autoDisableGlobalChorus", autoDisableGlobalChorus());
		xml.setAttribute("factoryResetOnLoad", m_bootOptions.factoryReset);
		xml.setAttribute("fastBoot", m_bootOptions.fastBoot);
		xml.setAttribute("pcmCardPath", juce::String::fromUTF8(m_pcmCardPath.c_str()));
		xml.setAttribute("styleCardPath", juce::String::fromUTF8(m_styleCardPath.c_str()));
		xml.setAttribute("styleCardIndex", static_cast<int>(m_styleCardIndex));
		copyXmlToBinary(xml, _destination);
	}

	void Processor::setStateInformation(const void* _data, const int _sizeInBytes)
	{
		if(!_data || _sizeInBytes <= 0)
			return;
		const auto xml = getXmlFromBinary(_data, _sizeInBytes);
		if(!xml || !xml->hasTagName("Emu88PlayerState"))
			return;

		const auto gain = std::clamp(
			static_cast<float>(xml->getDoubleAttribute("outputGain", outputGain())),
			kMinimumOutputGain, kMaximumOutputGain);
		m_outputGain.store(gain, std::memory_order_relaxed);
		if(m_outputGainParam)
			static_cast<juce::AudioProcessorParameter*>(m_outputGainParam)->setValue(
				m_outputGainParam->convertTo0to1(gain));

		const bool limiter = xml->getBoolAttribute("outputLimiter", outputLimiterEnabled());
		m_limiterEnabled.store(limiter, std::memory_order_relaxed);
		if(m_limiterParam)
			static_cast<juce::AudioProcessorParameter*>(m_limiterParam)->setValue(limiter ? 1.0f : 0.0f);

		const auto rMode = xml->getIntAttribute("resamplerMode", static_cast<int>(resamplerMode()));
		if(rMode >= 0 && rMode < static_cast<int>(synthLib::Resampler::Mode::Count))
		{
			const auto mode = static_cast<synthLib::Resampler::Mode>(rMode);
			m_resamplerMode.store(rMode, std::memory_order_relaxed);
			const juce::ScopedLock lock(getCallbackLock());
			if(m_engine)
				m_engine->setResamplerMode(mode);
			for(int ch = 1; ch < kNumChannelBuses; ++ch)
				if(m_channelSlots[ch].engine)
					m_channelSlots[ch].engine->setResamplerMode(mode);
		}

		const auto aMode = xml->getIntAttribute("analogOutputMode", static_cast<int>(m_analogOutputMode));
		if(aMode >= 0 && emu88Lib::isAnalogOutputModeValue(static_cast<uint32_t>(aMode)))
		{
			const auto mode = static_cast<emu88Lib::AnalogOutputMode>(aMode);
			if(mode != m_analogOutputMode)
			{
				m_analogOutputMode = mode;
				const juce::ScopedLock lock(getCallbackLock());
				if(m_device && m_engine)
				{
					m_device->setAnalogOutputMode(mode);
					if(getSampleRate() > 0.0)
						m_engine->setPreferredDeviceSamplerate(0.0f);
				}
				for(int ch = 1; ch < kNumChannelBuses; ++ch)
				{
					auto& slot = m_channelSlots[ch];
					if(slot.device && slot.engine)
					{
						slot.device->setAnalogOutputMode(mode);
						if(getSampleRate() > 0.0)
							slot.engine->setPreferredDeviceSamplerate(0.0f);
					}
				}
			}
		}

		m_reverseOutputChannels.store(xml->getBoolAttribute("reverseOutputChannels", m_reverseOutputChannels.load()));

		const bool prevSeparate = m_separateChannelOutputs.load(std::memory_order_acquire);
		const bool newSeparate = !isStandalone() && xml->getBoolAttribute("separateChannelOutputs", prevSeparate);
		m_separateChannelOutputs.store(newSeparate, std::memory_order_release);

		const bool prevRev = autoDisableGlobalReverb();
		const bool newRev = xml->getBoolAttribute("autoDisableGlobalReverb", prevRev);
		m_autoDisableGlobalReverb.store(newRev, std::memory_order_relaxed);
		if(m_autoDisableReverbParam)
			static_cast<juce::AudioProcessorParameter*>(m_autoDisableReverbParam)->setValue(newRev ? 1.0f : 0.0f);

		const bool prevCho = autoDisableGlobalChorus();
		const bool newCho = xml->getBoolAttribute("autoDisableGlobalChorus", prevCho);
		m_autoDisableGlobalChorus.store(newCho, std::memory_order_relaxed);
		if(m_autoDisableChorusParam)
			static_cast<juce::AudioProcessorParameter*>(m_autoDisableChorusParam)->setValue(newCho ? 1.0f : 0.0f);

		const int stateVersion = xml->getIntAttribute("version", 1);
		auto newBoot = m_bootOptions;
		newBoot.factoryReset = xml->getBoolAttribute("factoryResetOnLoad", m_bootOptions.factoryReset);
		if(isStandalone() || stateVersion >= 2)
			newBoot.fastBoot = xml->getBoolAttribute("fastBoot", m_bootOptions.fastBoot);
		const bool bootChanged = (newBoot.factoryReset != m_bootOptions.factoryReset) ||
		                         (newBoot.fastBoot != m_bootOptions.fastBoot);
		m_bootOptions = newBoot;

		const auto newPcmPath = xml->getStringAttribute("pcmCardPath", juce::String::fromUTF8(m_pcmCardPath.c_str())).toStdString();
		const auto newStylePath = xml->getStringAttribute("styleCardPath", juce::String::fromUTF8(m_styleCardPath.c_str())).toStdString();
		const auto requestedStyleIdx = static_cast<size_t>(std::max(0, xml->getIntAttribute("styleCardIndex", static_cast<int>(m_styleCardIndex))));

		bool cardsChanged = false;
		std::string err;
		if(newPcmPath != m_pcmCardPath)
		{
			if(setCardPathInternal(CardSlot::Pcm, newPcmPath, false, err))
				cardsChanged = true;
		}
		if(newStylePath != m_styleCardPath)
		{
			if(setCardPathInternal(CardSlot::Style, newStylePath, false, err))
				cardsChanged = true;
		}
		if(requestedStyleIdx < emu88Lib::ProE::cardCount(m_styleCardImage) && requestedStyleIdx != m_styleCardIndex)
		{
			m_styleCardIndex = requestedStyleIdx;
			m_styleCard = emu88Lib::ProE::cardInImage(m_styleCardImage, m_styleCardIndex);
			cardsChanged = true;
		}

		auto targetModel = m_deviceModel;
		const auto modelIdVal = xml->getIntAttribute("deviceModelId", -1);
		if(modelIdVal >= 0 && emu88Lib::isDeviceModelValue(static_cast<uint32_t>(modelIdVal)))
		{
			targetModel = static_cast<emu88Lib::DeviceModel>(modelIdVal);
		}
		else if(xml->hasAttribute("deviceModel"))
		{
			try
			{
				targetModel = parseDevice(xml->getStringAttribute("deviceModel").toStdString());
			}
			catch(const std::exception&) {}
		}

		const bool wantPowered = xml->getBoolAttribute("poweredOn", isPoweredOn());
		if(!wantPowered)
		{
			if(isPoweredOn())
				setPower(false);
			m_deviceModel = targetModel;
			m_appliedAutoDisableReverb = newRev;
			m_appliedAutoDisableChorus = newCho;
			return;
		}

		if(targetModel != m_deviceModel || !isPoweredOn() || bootChanged || cardsChanged)
		{
			replaceDevice(targetModel, false);
			return;
		}

		if(newSeparate != prevSeparate)
			syncChannelEngines(true);

		{
			const juce::ScopedLock lock(getCallbackLock());
			const bool revChanged = newRev != m_appliedAutoDisableReverb;
			const bool choChanged = newCho != m_appliedAutoDisableChorus;
			m_appliedAutoDisableReverb = newRev;
			m_appliedAutoDisableChorus = newCho;
			if(revChanged || choChanged || newRev || newCho)
				applyAutoEffectOverridesLocked(revChanged || newRev, choChanged || newCho);
		}
	}

	void Processor::processBlock(juce::AudioBuffer<float>& _buffer, juce::MidiBuffer& _midi)
	{
		juce::ScopedNoDenormals noDenormals;

		const auto gain = m_outputGainParam ? m_outputGainParam->get() : m_outputGain.load(std::memory_order_relaxed);
		m_outputGain.store(gain, std::memory_order_relaxed);
		const auto limiter = m_limiterParam ? m_limiterParam->get() : m_limiterEnabled.load(std::memory_order_relaxed);
		m_limiterEnabled.store(limiter, std::memory_order_relaxed);

		const bool disableRev = m_autoDisableReverbParam ? m_autoDisableReverbParam->get()
		                                                 : m_autoDisableGlobalReverb.load(std::memory_order_relaxed);
		m_autoDisableGlobalReverb.store(disableRev, std::memory_order_relaxed);
		const bool disableCho = m_autoDisableChorusParam ? m_autoDisableChorusParam->get()
		                                                 : m_autoDisableGlobalChorus.load(std::memory_order_relaxed);
		m_autoDisableGlobalChorus.store(disableCho, std::memory_order_relaxed);

		if(m_engine && m_device && m_device->isValid() && !m_dataRequestsRunning.load(std::memory_order_acquire))
		{
			const bool revChanged = disableRev != m_appliedAutoDisableReverb;
			const bool choChanged = disableCho != m_appliedAutoDisableChorus;
			if(revChanged || choChanged)
			{
				m_appliedAutoDisableReverb = disableRev;
				m_appliedAutoDisableChorus = disableCho;
				applyAutoEffectOverridesLocked(revChanged, choChanged);
			}
		}

		const int numSamples = _buffer.getNumSamples();
		_buffer.clear();

		if(numSamples <= 0)
		{
			if(m_engine && m_device && m_device->isValid() && !m_dataRequestsRunning.load(std::memory_order_acquire))
				addMidiBuffer(_midi, 0, synthLib::MidiEventSource::Host);
			_midi.clear();
			return;
		}

		if(!m_engine || !m_device || !m_device->isValid())
		{
			_midi.clear();
			// Drop what arrived while off, rather than playing it all at the next power-on.
			takeLiveMidi(numSamples, false);
			std::vector<synthLib::SMidiEvent> discarded;
			m_midiPlayer.processBlock(discarded, static_cast<uint32_t>(numSamples), getSampleRate(), false);
			// Preserve the recording timeline while the board is off or unavailable.
			if(_buffer.getNumChannels() > 0)
				recordBlock(_buffer);
			return;
		}

		// A data request run has the board: silence, live input dropped and the song held where it is.
		if(m_dataRequestsRunning.load(std::memory_order_acquire))
		{
			_midi.clear();
			takeLiveMidi(numSamples, false);
			if(_buffer.getNumChannels() > 0)
				recordBlock(_buffer);
			return;
		}

		if(m_pendingBootEffectSamples > 0)
		{
			const uint64_t step = static_cast<uint64_t>(numSamples);
			if(m_pendingBootEffectSamples <= step)
			{
				m_pendingBootEffectSamples = 0;
				applyAutoEffectOverridesLocked(disableRev, disableCho);
			}
			else
			{
				m_pendingBootEffectSamples -= step;
			}
		}

		// The standalone detaches the player's merged input, so this is empty there; inputs arrive
		// through jucePlayer::MidiInputRouting, per part group.
		addMidiBuffer(_midi, 0, synthLib::MidiEventSource::Host);
		_midi.clear();
		takeLiveMidi(numSamples, true);

		std::vector<synthLib::SMidiEvent> playerEvents;
		m_midiPlayer.processBlock(playerEvents, static_cast<uint32_t>(numSamples),
		                          getSampleRate());
		for(auto& event : playerEvents)
			deliverMidi(event);

		float bpm = 120.0f;
		double ppqPos = 0.0;
		bool isPlaying = false;
		bool hasPpqPosition = false;
		if(const auto* playHead = getPlayHead())
		{
			if(const auto pos = playHead->getPosition())
			{
				isPlaying = pos->getIsPlaying();
				if(const auto hostBpm = pos->getBpm())
					bpm = static_cast<float>(*hostBpm);
				if(const auto hostPpq = pos->getPpqPosition())
				{
					ppqPos = *hostPpq;
					hasPpqPosition = true;
				}
			}
		}

		if(m_scratchLeft.size() < static_cast<size_t>(numSamples))
			m_scratchLeft.resize(static_cast<size_t>(numSamples), 0.0f);
		if(m_scratchRight.size() < static_cast<size_t>(numSamples))
			m_scratchRight.resize(static_cast<size_t>(numSamples), 0.0f);

		float* mainLeft = nullptr;
		float* mainRight = nullptr;
		juce::AudioBuffer<float> mainBusBuffer;
		if(isOutputBusEnabled(0))
		{
			mainBusBuffer = getBusBuffer(_buffer, false, 0);
			if(mainBusBuffer.getNumChannels() >= 2)
			{
				mainLeft = mainBusBuffer.getWritePointer(0);
				mainRight = mainBusBuffer.getWritePointer(1);
			}
		}
		if(!mainLeft || !mainRight)
		{
			std::fill_n(m_scratchLeft.data(), numSamples, 0.0f);
			std::fill_n(m_scratchRight.data(), numSamples, 0.0f);
			mainLeft = m_scratchLeft.data();
			mainRight = m_scratchRight.data();
		}

		struct RenderTask
		{
			int channel = 0;
			synthLib::Plugin* engine = nullptr;
			synthLib::StereoPeakLimiter* limiter = nullptr;
			ChannelSlot* slot = nullptr;
			float* outLeft = nullptr;
			float* outRight = nullptr;
		};
		std::array<RenderTask, kNumChannelBuses> tasks;
		size_t taskCount = 0;
		tasks[taskCount++] = {0, m_engine.get(), &m_outputLimiter, nullptr, mainLeft, mainRight};

		if(m_separatedChannelMask != 0)
		{
			for(int ch = 1; ch < kNumChannelBuses; ++ch)
			{
				if((m_separatedChannelMask & (1u << ch)) == 0)
					continue;
				auto& slot = m_channelSlots[ch];
				if(!slot.engine || slot.sleeping || !isOutputBusEnabled(ch))
					continue;
				auto chBus = getBusBuffer(_buffer, false, ch);
				if(chBus.getNumChannels() < 2)
					continue;
				tasks[taskCount++] = {ch, slot.engine.get(), &slot.limiter, &slot,
				                      chBus.getWritePointer(0), chBus.getWritePointer(1)};
			}
		}

		struct RenderContext
		{
			std::array<RenderTask, kNumChannelBuses>* tasks = nullptr;
			size_t numSamples = 0;
			float bpm = 120.0f;
			double ppqPos = 0.0;
			bool isPlaying = false;
			bool hasPpqPosition = false;
			float gain = 1.0f;
			bool limiterEnabled = false;
			uint32_t sleepThresholdSamples = 66150;
			std::atomic<bool> pendingRate{false};
		};
		RenderContext ctx;
		ctx.tasks = &tasks;
		ctx.numSamples = static_cast<size_t>(numSamples);
		ctx.bpm = bpm;
		ctx.ppqPos = ppqPos;
		ctx.isPlaying = isPlaying;
		ctx.hasPpqPosition = hasPpqPosition;
		ctx.gain = gain;
		ctx.limiterEnabled = limiter;
		const double sr = getSampleRate() > 0.0 ? getSampleRate() : 44100.0;
		ctx.sleepThresholdSamples = static_cast<uint32_t>(std::max(1.0, sr * 1.5));

		const auto runTask = [](void* _rawCtx, const size_t _idx)
		{
			auto* c = static_cast<RenderContext*>(_rawCtx);
			auto& t = (*c->tasks)[_idx];
			synthLib::TAudioInputs inputs{};
			synthLib::TAudioOutputs outputs{t.outLeft, t.outRight};
			t.engine->process(inputs, outputs, c->numSamples,
			                  c->bpm, c->ppqPos, c->isPlaying, c->hasPpqPosition);
			if(t.engine->hasPendingDeviceSamplerate())
				c->pendingRate.store(true, std::memory_order_relaxed);
			if(c->gain != 1.0f)
			{
				for(size_t i = 0; i < c->numSamples; ++i)
				{
					t.outLeft[i] *= c->gain;
					t.outRight[i] *= c->gain;
				}
			}
			t.limiter->process(t.outLeft, t.outRight, c->numSamples, c->limiterEnabled);

			if(t.slot)
			{
				t.slot->discardMidiOut.clear();
				t.engine->getMidiOut(t.slot->discardMidiOut);
				float peak = 0.0f;
				for(size_t i = 0; i < c->numSamples; ++i)
					peak = std::max(peak, std::max(std::abs(t.outLeft[i]), std::abs(t.outRight[i])));
				if(t.slot->activeNotes == 0 && !t.slot->sustainHeld && peak < 2.0e-5f)
				{
					const uint64_t nextSilent = static_cast<uint64_t>(t.slot->silentSamples) + c->numSamples;
					t.slot->silentSamples = static_cast<uint32_t>(std::min<uint64_t>(nextSilent, c->sleepThresholdSamples));
					if(t.slot->silentSamples >= c->sleepThresholdSamples)
						t.slot->sleeping = true;
				}
				else
				{
					t.slot->silentSamples = 0;
				}
			}
		};

		if(taskCount > 1 && m_workerPool)
			m_workerPool->run(taskCount, runTask, &ctx);
		else
		{
			for(size_t i = 0; i < taskCount; ++i)
				runTask(&ctx, i);
		}

		// The device can change its clock while playing. Switching the resampler over builds and
		// prewarms new filters, so Plugin only records the new rate here - apply it off this thread.
		if(ctx.pendingRate.load(std::memory_order_relaxed))
			triggerAsyncUpdate();

		if(mainBusBuffer.getNumChannels() >= 2)
			recordBlock(mainBusBuffer);
		// Hardware routing must not reverse the logical stereo recording.
		if(m_reverseOutputChannels.load() && mainLeft && mainRight)
			for(int i = 0; i < numSamples; ++i)
				std::swap(mainLeft[i], mainRight[i]);

		std::vector<synthLib::SMidiEvent> midiOut;
		m_engine->getMidiOut(midiOut);
		for(const auto& event : midiOut)
		{
			if(m_portMidiBridge)
				m_portMidiBridge->enqueueOutput(event);

			juce::MidiMessage message;
			if(!event.sysex.empty() && event.sysex.size() >= 2)
				message = juce::MidiMessage::createSysExMessage(event.sysex.data() + 1,
					static_cast<int>(event.sysex.size() - 2));
			else
			{
				const uint8_t bytes[3]{event.a, event.b, event.c};
				const int length = synthLib::MidiBufferParser::lengthFromStatusByte(event.a);
				if(length <= 0 || length > 3)
					continue;
				message = juce::MidiMessage(bytes, length);
			}
			_midi.addEvent(message, static_cast<int>(std::min<uint32_t>(
				event.offset, static_cast<uint32_t>(std::max(0, numSamples - 1)))));
		}
	}

	bool Processor::startRecording()
	{
		if(m_recorder)
			return true;

		// The writer stamps the rate into the header once, so there has to be a
		// running audio device to take it from.
		const auto sampleRate = getSampleRate();
		if(sampleRate <= 0.0)
			return false;

		const auto name = "88emuPlayer " +
			juce::Time::getCurrentTime().formatted("%Y-%m-%d %H-%M-%S") + ".wav";
		auto file = juce::File::getSpecialLocation(juce::File::tempDirectory)
			.getChildFile(name).getNonexistentSibling();

		auto recorder = std::make_unique<synthLib::AsyncWriter>(file.getFullPathName().toStdString(),
			static_cast<uint32_t>(sampleRate));

		// Sized here so the audio callback never grows the staging block itself.
		std::vector<uint32_t> block;
		block.reserve(static_cast<size_t>(std::max(1, getBlockSize())) * 2);

		const juce::ScopedLock lock(getCallbackLock());
		m_recordingFile = std::move(file);
		m_recordBlock = std::move(block);
		m_recordedFrames = 0;
		m_recorder = std::move(recorder);
		m_recording.store(true, std::memory_order_relaxed);
		return true;
	}

	juce::File Processor::stopRecording()
	{
		std::unique_ptr<synthLib::AsyncWriter> recorder;
		juce::File file;
		uint64_t frames = 0;

		{
			const juce::ScopedLock lock(getCallbackLock());
			recorder = std::move(m_recorder);
			file = m_recordingFile;
			frames = m_recordedFrames;
			m_recordingFile = juce::File();
			m_recordedFrames = 0;
			m_recording.store(false, std::memory_order_relaxed);
		}

		if(!recorder)
			return {};

		// Draining and joining the writer thread happens outside the lock: it can
		// take up to one of its poll intervals and must not stall the audio callback.
		recorder->setFinished();
		recorder.reset();

		if(!frames || !file.existsAsFile())
		{
			file.deleteFile();
			return {};
		}
		return file;
	}

	// Runs on the audio thread. synthLib::AsyncWriter owns the disk I/O thread,
	// which is what makes the length unbounded; staging a whole block first keeps
	// its mutex to one lock per callback instead of one per sample.
	void Processor::recordBlock(const juce::AudioBuffer<float>& _buffer)
	{
		if(!m_recorder)
			return;

		const auto frames = _buffer.getNumSamples();
		const auto* left = _buffer.getReadPointer(0);
		const auto* right = _buffer.getNumChannels() > 1 ? _buffer.getReadPointer(1) : left;

		// 24 bit two's complement, the word format the writer expects.
		constexpr auto fullScale = 8388607.0f;
		const auto to24 = [](const float _v)
		{
			return static_cast<uint32_t>(juce::roundToInt(std::clamp(_v, -1.0f, 1.0f) * fullScale)) & 0xffffff;
		};

		m_recordBlock.clear();
		for(int i = 0; i < frames; ++i)
		{
			m_recordBlock.push_back(to24(left[i]));
			m_recordBlock.push_back(to24(right[i]));
		}

		m_recorder->append([this](std::vector<uint32_t>& _out)
		{
			_out.insert(_out.end(), m_recordBlock.begin(), m_recordBlock.end());
		});
		m_recordedFrames += static_cast<uint64_t>(frames);
	}

	bool Processor::startDataRequests(std::vector<DataRequest> _requests)
	{
		if(m_dataRequestsRunning.load(std::memory_order_acquire) || _requests.empty())
			return false;
		// The previous run has finished, it only has to be collected.
		if(m_dataRequestThread.joinable())
			m_dataRequestThread.join();

		uint32_t generation;
		{
			const juce::ScopedLock lock(getCallbackLock());
			if(!m_engine || !m_device || !m_device->isValid())
				return false;
			generation = m_deviceGeneration;
			{
				std::lock_guard statusLock(m_dataRequestMutex);
				m_dataRequestStatus = {};
				m_dataRequestStatus.running = true;
				m_dataRequestStatus.total = _requests.size();
			}
			m_dataRequestsAbort.store(false, std::memory_order_release);
			m_dataRequestsRunning.store(true, std::memory_order_release);
		}
		m_dataRequestThread = std::thread([this, requests = std::move(_requests), generation]
		{
			runDataRequests(requests, generation);
		});
		return true;
	}

	Processor::DataRequestStatus Processor::dataRequestStatus() const
	{
		std::lock_guard lock(m_dataRequestMutex);
		return m_dataRequestStatus;
	}

	void Processor::runDataRequests(const std::vector<DataRequest>& _requests, const uint32_t _generation)
	{
		// How long the board may take to answer. In emulation the SC-55s answer a parameter within 9 ms, the
		// SC-8820 within 6 and the SC-8850 within 2; one that has nothing at an address says nothing at all.
		constexpr double timeoutSeconds = 0.1;
		// A board that answers none of the first few does not answer data requests at all.
		constexpr size_t giveUpAfter = 4;

		const auto sampleRate = getSampleRate();
		const auto blockSize = static_cast<size_t>(std::max(32, getBlockSize()));
		if(sampleRate <= 0.0)
		{
			finishDataRequests("The audio device is not running.");
			return;
		}

		std::vector<synthLib::SMidiEvent> midiOut;
		for(size_t i = 0; i < _requests.size(); ++i)
		{
			const auto& request = _requests[i];
			bool answered = false;
			double elapsed = 0.0;
			bool first = true;
			while(!answered && elapsed < std::max(timeoutSeconds, request.timeoutSeconds))
			{
				if(m_dataRequestsAbort.load(std::memory_order_acquire))
				{
					finishDataRequests("Cancelled.");
					return;
				}
				midiOut.clear();
				{
					const juce::ScopedLock lock(getCallbackLock());
					if(_generation != m_deviceGeneration || !m_engine)
					{
						finishDataRequests("The device changed.");
						return;
					}
					if(first)
					{
						// A request changes nothing on the board, so it bypasses the part state.
						synthLib::SMidiEvent event(synthLib::MidiEventSource::Host);
						event.sysex.assign(request.sysex.begin(), request.sysex.end());
						event.port = request.port;
						m_engine->addMidiEvent(event);
						first = false;
					}
					m_engine->process({}, {}, blockSize, 120.0f, 0.0f, false, false);
					m_engine->getMidiOut(midiOut);
				}
				for(const auto& event : midiOut)
				{
					if(event.sysex.empty())
						continue;
					if(m_laDialect)
					{
						// The piece that ends where the request does is the last
						emu88Lib::mt32::Dt1 dt1;
						if(emu88Lib::mt32::parseDt1(event.sysex.data(), event.sysex.size(), dt1) &&
						   emu88Lib::mt32::toLinear(dt1.address) + dt1.size >=
						   emu88Lib::mt32::toLinear(request.address) + std::max<uint32_t>(1, request.size))
							answered = true;
						m_laState.processReply(event);
						continue;
					}
					// A board with one MIDI OUT answers every port's request there, so the address is what tells.
					emu88Lib::gs::Dt1 dt1;
					if(emu88Lib::gs::parseDt1(event.sysex.data(), event.sysex.size(), dt1) &&
					   dt1.address == request.address)
						answered = true;
					m_partState.processReply(event, request.port);
				}
				elapsed += static_cast<double>(blockSize) / sampleRate;
			}

			size_t answeredCount;
			{
				std::lock_guard lock(m_dataRequestMutex);
				++m_dataRequestStatus.done;
				if(answered)
					++m_dataRequestStatus.answered;
				answeredCount = m_dataRequestStatus.answered;
			}
			if(!answeredCount && i + 1 >= giveUpAfter)
			{
				finishDataRequests("The device does not answer data requests.");
				return;
			}
		}
		finishDataRequests({});
	}

	void Processor::finishDataRequests(const std::string& _error)
	{
		{
			std::lock_guard lock(m_dataRequestMutex);
			m_dataRequestStatus.running = false;
			m_dataRequestStatus.error = _error;
		}
		const juce::ScopedLock lock(getCallbackLock());
		m_dataRequestsRunning.store(false, std::memory_order_release);
	}

	juce::AudioProcessorEditor* Processor::createEditor()
	{
		return new Editor(*this);
	}
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
	return new emu88Player::Processor();
}
