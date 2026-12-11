#include "AudioDeviceService.h"

namespace {

bool hasOpenOutput(const juce::AudioDeviceManager &manager) {
  auto *device = manager.getCurrentAudioDevice();
  return device != nullptr && device->isOpen() &&
         !device->getActiveOutputChannels().isZero();
}

} // namespace

AudioDeviceService::AudioDeviceService(juce::AudioProcessor &processor,
                                       juce::File settingsFile)
    : file(std::move(settingsFile)) {
  restore();
  observedDevice = hasDevice();
  manager.addChangeListener(this);
  player.setProcessor(&processor);
  manager.addAudioCallback(&player);
}

AudioDeviceService::~AudioDeviceService() {
  stopTimer();
  manager.removeChangeListener(this);
  manager.removeAudioCallback(&player);
  player.setProcessor(nullptr);
}

void AudioDeviceService::publishStatus(const juce::String &diagnostic) {
  deviceAvailable.store(hasOpenOutput(manager));
  const juce::ScopedLock lock(statusLock);
  error = diagnostic;
}

AudioDeviceState AudioDeviceService::state(bool rescan) {
  AudioDeviceState result;
  for (auto *type : manager.getAvailableDeviceTypes())
    result.driverTypes.add(type->getTypeName());
  result.currentDriver = manager.getCurrentAudioDeviceType();
  result.setup = manager.getAudioDeviceSetup();
  if (auto *type = manager.getCurrentDeviceTypeObject()) {
    result.hasDriver = true;
    if (rescan)
      type->scanForDevices();
    result.outputDevices = type->getDeviceNames(false);
    result.separateInputsAndOutputs = type->hasSeparateInputsAndOutputs();
  }
  if (hasOpenOutput(manager)) {
    auto *device = manager.getCurrentAudioDevice();
    result.hasDevice = true;
    result.deviceName = device->getName();
    result.sampleRates = device->getAvailableSampleRates();
    result.bufferSizes = device->getAvailableBufferSizes();
    result.channelNames = device->getOutputChannelNames();
    result.activeChannels = device->getActiveOutputChannels();
    result.sampleRate = device->getCurrentSampleRate();
    result.bufferSize = device->getCurrentBufferSizeSamples();
    result.bitDepth = device->getCurrentBitDepth();
    result.outputLatency = device->getOutputLatencyInSamples();
    result.hasControlPanel = device->hasControlPanel();
  }
  return result;
}

juce::String AudioDeviceService::save() {
  auto xml = manager.createStateXml();
  if (xml == nullptr) {
    auto *device = manager.getCurrentAudioDevice();
    if (device == nullptr)
      return {};
    const auto setup = manager.getAudioDeviceSetup();
    xml = std::make_unique<juce::XmlElement>("DEVICESETUP");
    xml->setAttribute("deviceType", device->getTypeName());
    xml->setAttribute("audioOutputDeviceName", setup.outputDeviceName);
    xml->setAttribute("audioInputDeviceName", setup.inputDeviceName);
    xml->setAttribute("audioDeviceRate", device->getCurrentSampleRate());
    xml->setAttribute("audioDeviceBufferSize",
                      device->getCurrentBufferSizeSamples());
    if (!setup.useDefaultInputChannels)
      xml->setAttribute("audioDeviceInChans", setup.inputChannels.toString(2));
    if (!setup.useDefaultOutputChannels)
      xml->setAttribute("audioDeviceOutChans",
                        setup.outputChannels.toString(2));
  }
  juce::TemporaryFile temporary(file);
  if (!xml->writeTo(temporary.getFile()) ||
      !temporary.overwriteTargetFileWithTemporary())
    return L"无法保存音频设备设置: " + file.getFullPathName();
  return {};
}

void AudioDeviceService::restore() {
  firstRun = !file.existsAsFile();
  juce::String restoreError;
  if (!firstRun) {
    restoreError = openSavedDevice();
    if (restoreError.isEmpty()) {
      publishStatus({});
      return;
    }
    juce::Logger::writeToLog(restoreError);
    manager.closeAudioDevice();
  }

  auto diagnostic = openDefaultDevice();
  if (diagnostic.isEmpty()) {
    restoredWithFallback = !firstRun;
    if (restoredWithFallback) {
      const auto setup = manager.getAudioDeviceSetup();
      juce::Logger::writeToLog(L"已打开默认音频输出设备 " +
                              setup.outputDeviceName + L" (" +
                              manager.getCurrentAudioDeviceType() + L")");
    }
    diagnostic = save();
  } else if (restoreError.isNotEmpty()) {
    diagnostic = restoreError + L"\n" + diagnostic;
  }
  publishStatus(diagnostic);
}

juce::String AudioDeviceService::openSavedDevice() {
  const auto xml = juce::XmlDocument::parse(file);
  if (xml == nullptr || !xml->hasTagName("DEVICESETUP"))
    return L"音频设备设置格式无效: " + file.getFullPathName();

  // JUCE 可能根据设备名称改选驱动。以保存的输出名称和驱动核对实际打开的设备。
  const auto savedDriver = xml->getStringAttribute("deviceType");
  auto savedOutput = xml->getStringAttribute("audioDeviceName");
  if (savedOutput.isEmpty())
    savedOutput = xml->getStringAttribute("audioOutputDeviceName");
  auto diagnostic = manager.initialise(0, 2, xml.get(), false);
  if (diagnostic.isEmpty() &&
      (!hasOpenOutput(manager) || savedOutput.isEmpty() ||
       manager.getAudioDeviceSetup().outputDeviceName != savedOutput ||
       (savedDriver.isNotEmpty() && manager.getCurrentAudioDeviceType() != savedDriver))) {
    diagnostic = L"没有打开保存的音频输出设备 " + savedOutput;
  }
  if (diagnostic.isNotEmpty())
    return L"无法恢复音频输出设置: " + diagnostic;
  return {};
}

juce::String AudioDeviceService::openDefaultDevice() {
  auto diagnostic = manager.initialiseWithDefaultDevices(0, 2);
  if (diagnostic.isEmpty() && !hasOpenOutput(manager)) {
    manager.closeAudioDevice();
    diagnostic = L"没有可用的音频输出设备";
  }
  return diagnostic;
}

void AudioDeviceService::setDriverAsync(juce::String name,
                                         std::function<void(juce::String)> completion) {
  if (manager.getCurrentAudioDeviceType() == name) {
    completion(hasOpenOutput(manager) ? juce::String{} : L"当前驱动没有可用的输出设备");
    return;
  }
  nextDriver = std::move(name);
  driverCompletion = std::move(completion);
  if (manager.getCurrentAudioDevice() == nullptr) {
    timerCallback();
    return;
  }
  // JUCE 8 的 setCurrentAudioDeviceType 在关闭旧驱动后同步等待 1500 ms。
  // 单独释放设备，等同样的驱动切换间隔后在消息线程打开，期间保持消息分发。
  manager.closeAudioDevice();
  deviceAvailable.store(false);
  startTimer(1500);
}

void AudioDeviceService::timerCallback() {
  stopTimer();
  manager.setCurrentAudioDeviceType(nextDriver, true);
  const auto diagnostic = manager.getCurrentAudioDeviceType() == nextDriver &&
                                  hasOpenOutput(manager)
                              ? save() : juce::String(L"无法切换到音频驱动 ") + nextDriver;
  nextDriver.clear();
  observedDevice = hasOpenOutput(manager);
  recoveryRequested = false;
  publishStatus(diagnostic);
  sendChangeMessage();
  auto finished = std::move(driverCompletion);
  finished(diagnostic);
}

juce::String AudioDeviceService::apply(
    const juce::AudioDeviceManager::AudioDeviceSetup &setup) {
  auto diagnostic = manager.setAudioDeviceSetup(setup, true);
  if (diagnostic.isEmpty() && !hasOpenOutput(manager))
    diagnostic = L"所选设备没有打开音频输出。";
  if (diagnostic.isEmpty())
    diagnostic = save();
  publishStatus(diagnostic);
  return diagnostic;
}

juce::String AudioDeviceService::showControlPanel() {
  if (auto *device = manager.getCurrentAudioDevice()) {
    if (device->hasControlPanel() && device->showControlPanel()) {
      // 面板可能已修改硬件时钟和缓冲。0 要求 JUCE 从重建的设备读取当前采样率与首选周期。
      auto setup = manager.getAudioDeviceSetup();
      setup.sampleRate = 0.0;
      setup.bufferSize = 0;
      manager.closeAudioDevice();
      return apply(setup);
    }
  }
  return {};
}

void AudioDeviceService::playTestSound() { manager.playTestSound(); }

bool AudioDeviceService::needsRecovery() const {
  // WASAPI 格式变化可以在同一个设备对象上重开失败，设备列表未必随之改变。
  return recoveryRequested || (hasDevice() && !hasOpenOutput(manager));
}

juce::String AudioDeviceService::recoverDefaultDevice() {
  recoveryRequested = false;
  if (hasOpenOutput(manager))
    return {};
  manager.closeAudioDevice();
  auto diagnostic = openDefaultDevice();
  if (diagnostic.isEmpty())
    diagnostic = save();
  publishStatus(diagnostic);
  observedDevice = hasDevice();
  sendChangeMessage();
  return diagnostic;
}

void AudioDeviceService::changeListenerCallback(juce::ChangeBroadcaster *) {
  if (isTimerRunning())
    return;
  const bool available = hasOpenOutput(manager);
  if (available) {
    recoveryRequested = false;
    publishStatus(save());
  } else {
    // 只在设备由可用变为断开时申请恢复。失败后等待设备变化或用户重新配置。
    if (observedDevice)
      recoveryRequested = true;
    deviceAvailable.store(false);
  }
  observedDevice = available;
  sendChangeMessage();
}
