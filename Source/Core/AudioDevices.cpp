#include "CoreImpl.h"

// Responsibilities: 设备变更与插件/导出的业务互斥；具体设备操作由 `AudioDeviceService` 执行。

namespace midi {

AudioDeviceState Core::audioDeviceState(bool rescan) {
  return impl->audio.state(rescan);
}

juce::String
Core::Impl::configureAudio(std::function<juce::String()> operation) {
  {
    StateLock lock(stateMutex);
    if (!audioSession.begin(Operation::configureDevice))
      return L"当前操作尚未结束，无法修改音频设备";
  }
  SessionOperation configuring{*this};
  // Concurrency: 原生控制面板可能泵送消息；操作标记保持置位，但不持有 `stateMutex`。
  return operation();
}

void Core::setAudioDriverAsync(const juce::String &name,
                               std::function<void(juce::String)> completion) {
  {
    std::unique_lock lock(impl->stateMutex);
    if (!impl->audioSession.begin(Impl::Operation::configureDevice)) {
      lock.unlock();
      completion(L"当前操作尚未结束，无法修改音频设备");
      return;
    }
  }
  impl->audio.setDriverAsync(name, [this, completion = std::move(completion)](juce::String error) {
    {
      Impl::StateLock lock(impl->stateMutex);
      impl->audioSession.finish();
    }
    completion(std::move(error));
  });
}

juce::String Core::configureAudioDevice(
    const juce::AudioDeviceManager::AudioDeviceSetup &setup) {
  return impl->configureAudio([&] { return impl->audio.apply(setup); });
}

juce::String Core::showAudioControlPanel() {
  return impl->configureAudio([&] { return impl->audio.showControlPanel(); });
}

void Core::playTestSound() {
  Impl::StateLock lock(impl->stateMutex);
  if (impl->audioSession.isIdle())
    impl->audio.playTestSound();
}

void Core::addAudioDeviceListener(juce::ChangeListener *listener) {
  impl->audio.addChangeListener(listener);
}
void Core::removeAudioDeviceListener(juce::ChangeListener *listener) {
  impl->audio.removeChangeListener(listener);
}

} // namespace midi
