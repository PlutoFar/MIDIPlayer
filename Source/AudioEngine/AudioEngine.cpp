#include "AudioEngine.h"
#include "../PluginBridge/PluginListSupport.h"
#include "../Utils/AudioThreadPriority.h"
#include "../Utils/DebugLogger.h"
#include "ExportAudioProcessing.h"

namespace {

// 按完整采样组切块。将同一采样的事件拆到两次 processBlock 会改变其时间和先后关系。
int pluginBlockLength(juce::MidiBufferIterator &next, juce::MidiBufferIterator end,
                      int offset, int limit) {
  int count = 0;
  int groupStart = offset;
  auto group = next;
  for (; next != end && (*next).samplePosition < offset + limit; ++next) {
    if ((*next).samplePosition != groupStart) {
      groupStart = (*next).samplePosition;
      group = next;
    }
    if (++count > PluginBridge::MidiPacketLimits::maxEventsPerBlock) {
      next = group;
      return groupStart - offset;
    }
  }
  return limit;
}

juce::String midiBlockError(PluginBridge::BlockResult result) {
  return result == PluginBridge::BlockResult::midiTooDense
             ? PluginBridge::midiDensityError() : PluginBridge::midiEventTooLargeError();
}

} // namespace

AudioEngine::AudioEngine()
    : AudioProcessor(BusesProperties().withOutput(
          "Output", juce::AudioChannelSet::stereo(), true)),
      juce::Thread("MIDI audio renderer") {}

AudioEngine::~AudioEngine() {
  suspendProcessing(true);
  stopRealtimeRenderer();
  midiPlayer.setPlaying(false);
  bridge.stop();
}

// Concurrency: 设备线程只发布原子配置，阻塞 IPC 由核心插件任务执行。
void AudioEngine::prepareToPlay(double sampleRate, int blockSize) {
  const juce::ScopedLock lock(getCallbackLock());
  // Invariant: MIDI 序列只有一个生产方；设备线程不得与 seek/导出并发发布序列快照。
  deviceSampleRate.store(sampleRate > 0.0 ? sampleRate : 44100.0);
  deviceBlockSize.store(blockSize > 0 ? blockSize : 512);
  deviceRevision.fetch_add(1);
}

AudioEngine::DeviceConfiguration AudioEngine::deviceConfiguration() {
  const juce::ScopedLock lock(getCallbackLock());
  return {deviceSampleRate.load(), deviceBlockSize.load(), configurationRevision()};
}

bool AudioEngine::preparePlugin(DeviceConfiguration configuration,
                                std::function<void(double)> prepareMidi) {
  const auto [sampleRate, blockSize, revision] = configuration;
  const bool wasSuspended = isSuspended();
  suspendProcessing(true);
  stopRealtimeRenderer();
  const bool ok = bridge.prepare(sampleRate, blockSize);
  if (ok)
    preparedRevision.store(revision);
  else
    setLastPluginError(bridge.getLastError());
  if (ok && prepareMidi)
    prepareMidi(sampleRate);
  const bool started = ok && startRealtimeRenderer(sampleRate, blockSize);
  suspendProcessing(wasSuspended);
  return started;
}

AudioEngine::OfflineExportSession::OfflineExportSession(
    AudioEngine &owner, std::unique_ptr<juce::MidiMessageSequence> sequence,
    double sampleRate)
    : engine(owner), rate(sampleRate) {
  player.setSequence(std::move(sequence), rate);
  if (!std::isfinite(durationSamples()) || durationSamples() <= 0.0) {
    preparation = juce::Result::fail(L"待导出的 MIDI 没有有效时长。");
    return;
  }
  player.resetForOfflineRender(rate);
  player.setPlaying(true);
  preparation = engine.prepareForOfflineExport(rate);
  active = preparation.wasOk();
}

AudioEngine::OfflineExportSession::~OfflineExportSession() { finish(); }

juce::Result AudioEngine::OfflineExportSession::finish() {
  if (!std::exchange(active, false))
    return juce::Result::ok();
  return engine.restoreFromOfflineExport();
}

juce::Result AudioEngine::OfflineExportSession::render(
    juce::AudioBuffer<float> &audio, juce::MidiBuffer &midi) {
  const auto rendered = engine.renderPluginBlock(
      player, MidiPlayer::ProcessMode::offline, audio, midi, rate);
  if (rendered == PluginBridge::BlockResult::rendered)
    return juce::Result::ok();
  if (rendered != PluginBridge::BlockResult::workerFailed)
    return juce::Result::fail(midiBlockError(rendered));
  const auto error = engine.bridge.getLastError();
  return juce::Result::fail(error.isEmpty() ? L"插件进程渲染失败。" : error);
}

juce::Result AudioEngine::prepareForOfflineExport(double sampleRate) {
  if (!bridge.isPluginLoaded())
    return juce::Result::fail(L"音频引擎或插件未准备好。");

  suspendProcessing(true);
  stopRealtimeRenderer();
  if (bridge.prepare(sampleRate, exportOfflineBlockSize, true,
                     PluginBridge::Command::beginExport))
    return juce::Result::ok();

  auto error = juce::String(L"无法初始化离线导出: ") + bridge.getLastError();
  const auto restored = restoreFromOfflineExport();
  if (restored.failed())
    error += L"\n" + restored.getErrorMessage();
  return juce::Result::fail(error);
}

juce::Result AudioEngine::restoreFromOfflineExport() {
  double liveSampleRate;
  int blockSize;
  unsigned revision;
  {
    const juce::ScopedLock lock(getCallbackLock());
    liveSampleRate = deviceSampleRate.load();
    blockSize = deviceBlockSize.load();
    revision = deviceRevision.load();
  }
  const bool restored = bridge.isPluginLoaded() &&
      bridge.prepare(liveSampleRate, blockSize, false,
                     PluginBridge::Command::endExport);
  if (restored) {
    midiPlayer.setSampleRate(liveSampleRate);
    // 插件已重新初始化。续播前恢复当前定位的控制器和踏板状态。
    if (midiPlayer.getPlaying())
      midiPlayer.seekTo(midiPlayer.getPositionInSamples(), true);
    preparedRevision.store(revision);
  }
  const bool started =
      restored && startRealtimeRenderer(liveSampleRate, blockSize);
  if (!started)
    midiPlayer.setPlaying(false);
  suspendProcessing(false);
  if (started)
    return juce::Result::ok();
  const auto diagnostic = restored ? getLastPluginError() : bridge.getLastError();
  if (!restored && bridge.isPluginLoaded())
    bridge.failRenderSession(diagnostic);
  return juce::Result::fail(L"无法恢复实时音频: " + diagnostic);
}

void AudioEngine::unloadPlugin() {
  suspendProcessing(true);
  stopRealtimeRenderer();
  midiPlayer.setPlaying(false);

  bridge.closeEditor();
  flushPluginStateBeforeUnload();
  bridge.unloadPlugin();

  suspendProcessing(false);
}

void AudioEngine::terminateCrashedPluginWorker() {
  suspendProcessing(true);
  stopRealtimeRenderer();
  bridge.terminateCrashedWorker();
  suspendProcessing(false);
}

bool AudioEngine::openPluginEditor() {
  if (!bridge.openEditor()) {
    setLastPluginError(bridge.getLastError());
    return false;
  }
  return true;
}

void AudioEngine::processBlock(juce::AudioBuffer<float> &buffer,
                               juce::MidiBuffer &midiMessages) {
  midiMessages.clear();
  if (requiresPrepare() || !bridge.isPluginLoaded()) {
    buffer.clear();
    return;
  }
  if (realtimeAudio.read(buffer) < buffer.getNumSamples())
    underrunCount.fetch_add(1, std::memory_order_relaxed);
  notify();
}

void AudioEngine::stopRealtimeRenderer() {
  signalThreadShouldExit();
  notify();
  // Ordering: IPC 自身有会话失败期限；线程结束前禁止释放其缓冲或插件映射。
  waitForThreadToExit(-1);
  if (midiPlayer.cursorRevision() != 0)
    midiPlayer.discardUnheardSamples(realtimeAudio.discard(midiPlayer.cursorRevision()));
}

bool AudioEngine::startRealtimeRenderer(double rate, int devicePeriod) {
  preparedRenderSampleRate = rate;
  renderQuantum = juce::jmin(devicePeriod, PluginBridge::SharedBlockLayout::maxSamples);
  // Reason: 缓存两个设备周期，分别用于当前输出和下一周期的跨进程渲染。
  realtimeAudio.prepare(devicePeriod * 2);
  realtimeBlock.setSize(2, renderQuantum);
  realtimeMidi.ensureSize(PluginBridge::MidiPacketLimits::maxPacketBytes);
  outputGain.reset(rate, 0.01);
  outputGain.setCurrentAndTargetValue(masterVolume.load());
  fadeOutDuration = juce::jmax(1, juce::roundToInt(rate * 0.05));
  fadeOutSamples = fadeOutDuration;
  seekCrossfadeDuration = juce::jmax(1, juce::roundToInt(rate * 0.003));
  seekCrossfadeSamples = 0;
  tailSamplesRendered = tailSilentSamples = 0;
  stopCleanupDone = false;
  setLatencySamples(getRenderLatencySamples());
  renderThreadStarted.reset();
  juce::String error = L"无法启动音频渲染线程。";
  if (startThread(juce::Thread::Priority::high)) {
    renderThreadStarted.wait(-1);
    if (renderThreadStartResult.wasOk())
      return true;
    error = renderThreadStartResult.getErrorMessage();
    stopRealtimeRenderer();
  }
  setLastPluginError(error);
  bridge.failRenderSession(error);
  return false;
}

void AudioEngine::run() {
  AudioThreadPriority priority;
  renderThreadStartResult = priority.enableRealtime();
  renderThreadStarted.signal();
  if (renderThreadStartResult.failed())
    return;

  try {
    while (!threadShouldExit()) {
      if (requiresPrepare()) {
        wait(-1);
        continue;
      }
      const int count = juce::jmin(renderQuantum, realtimeAudio.freeSamples());
      if (count == 0) {
        wait(-1);
        continue;
      }
      realtimeBlock.setSize(2, count, false, false, true);
      const auto revision = renderRealtimeBlock(realtimeBlock, realtimeMidi);
      if (bridge.getStatus() == PluginBridge::BridgeStatus::crashed)
        return;
      realtimeAudio.write(realtimeBlock, revision);
    }
  } catch (const std::exception &error) {
    setLastPluginError(juce::String(L"音频渲染失败: ") + error.what());
    bridge.failRenderSession(getLastPluginError());
    midiPlayer.setPlaying(false);
  }
}

bool AudioEngine::takeRealtimeMidiEventRejection(juce::String *message) {
  const auto result = realtimeMidiResult.exchange(PluginBridge::BlockResult::rendered);
  if (result == PluginBridge::BlockResult::rendered)
    return false;
  if (message != nullptr)
    *message = midiBlockError(result);
  return true;
}

uint32_t AudioEngine::renderRealtimeBlock(juce::AudioBuffer<float> &buffer,
                                         juce::MidiBuffer &midiMessages) {
  juce::ScopedNoDenormals noDenormals;

  if (requiresPrepare()) {
    buffer.clear();
    midiMessages.clear();
    return 0;
  }

  const double renderSampleRate = preparedRenderSampleRate;
  const auto rendered = renderPluginBlock(midiPlayer, MidiPlayer::ProcessMode::realtime,
                                          buffer, midiMessages, renderSampleRate);
  if (rendered != PluginBridge::BlockResult::rendered) {
    if (rendered != PluginBridge::BlockResult::workerFailed) {
      midiPlayer.setPlaying(false);
      // 失败块已静音。下一个块直接释放当前声部，继续保持插件会话可用。
      fadeOutSamples = 0;
      stopCleanupDone = true;
      midiPlayer.triggerStopCleanup();
      realtimeMidiResult.store(rendered);
      // 同一采样超限时，插件可能没有收到释放消息。重新准备实例以清除旧声部。
      if (rendered == PluginBridge::BlockResult::midiTooDense)
        deviceRevision.fetch_add(1);
    }
    buffer.clear();
    return 0;
  }

  const int numSamples = buffer.getNumSamples();
  bool isPlaying = midiPlayer.getPlaying();

  if (midiPlayer.isWaitingForTail()) {
    float blockLevel = 0.0f;
    for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
      blockLevel =
          juce::jmax(blockLevel, buffer.getMagnitude(ch, 0, numSamples));

    tailSamplesRendered += numSamples;
    tailSilentSamples =
        blockLevel < 0.00001f ? tailSilentSamples + numSamples : 0;
    const int silenceRequired =
        static_cast<int>(juce::jmax(1.0, renderSampleRate * 0.5));
    const int maximumTail =
        static_cast<int>(juce::jmax(1.0, renderSampleRate * 60.0));
    if ((tailSilentSamples >= silenceRequired || tailSamplesRendered >= maximumTail) &&
        midiPlayer.finishTail()) {
      isPlaying = false;
    }
  } else {
    tailSamplesRendered = 0;
    tailSilentSamples = 0;
  }

  // 复位块不消耗乐曲采样。曲首没有待衔接的前段，淡入会削弱零时刻的起音。
  const bool resetBlock = midiPlayer.consumeSeekOccurred();
  if (resetBlock) {
    buffer.clear();
    seekCrossfadeSamples = midiPlayer.getMusicalPosition().samplePosition > 0.0
                               ? seekCrossfadeDuration : 0;
  }

  if (!resetBlock && seekCrossfadeSamples > 0) {
    int toFade = juce::jmin(seekCrossfadeSamples, numSamples);
    float startGain =
        1.0f - (float)seekCrossfadeSamples / (float)seekCrossfadeDuration;
    float endGain = 1.0f - (float)(seekCrossfadeSamples - toFade) /
                               (float)seekCrossfadeDuration;
    buffer.applyGainRamp(0, toFade, startGain, endGain);
    seekCrossfadeSamples -= toFade;
  }

  if (!isPlaying && fadeOutSamples > 0) {
    int samplesToFade = juce::jmin(fadeOutSamples, numSamples);
    float startGain = (float)fadeOutSamples / (float)fadeOutDuration;
    float endGain =
        (float)(fadeOutSamples - samplesToFade) / (float)fadeOutDuration;

    buffer.applyGainRamp(0, samplesToFade, startGain, endGain);

    if (samplesToFade < numSamples) {
      for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
        buffer.clear(ch, samplesToFade, numSamples - samplesToFade);
    }

    fadeOutSamples -= samplesToFade;
  } else if (!isPlaying) {
    buffer.clear();
  } else if (isPlaying && fadeOutSamples != fadeOutDuration) {
    fadeOutSamples = fadeOutDuration;
    stopCleanupDone = false;
  }

  // Ordering: 停止淡出完成后才要求 `MidiPlayer` 在下一消费块发送声部释放事件。
  if (!isPlaying && fadeOutSamples <= 0 && !stopCleanupDone) {
    midiPlayer.triggerStopCleanup();
    stopCleanupDone = true;
  }

  if (midiPlayer.consumeCleanupOccurred()) {
    buffer.clear();
  }

  outputGain.setTargetValue(masterVolume.load());
  for (int i = 0; i < numSamples; ++i) {
    const float gain = outputGain.getNextValue();
    for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
      buffer.setSample(ch, i, buffer.getSample(ch, i) * gain);
  }
  return midiPlayer.renderedMusicRevision();
}

bool AudioEngine::loadPlugin(const juce::PluginDescription &description,
                             std::function<void(double)> prepareMidi) {
  if (!isVst3Instrument(description)) {
    setLastPluginError(L"请选择 VST3 乐器插件。");
    return false;
  }

  suspendProcessing(true);
  stopRealtimeRenderer();

  midiPlayer.setPlaying(false);
  bridge.closeEditor();
  flushPluginStateBeforeUnload();
  bridge.unloadPlugin();

  LOG_DEBUG("Loading plugin in worker: " + description.name);
  if (!bridge.loadPlugin(description)) {
    setLastPluginError(L"无法加载插件: " + bridge.getLastError());
    suspendProcessing(false);
    return false;
  }

  if (!preparePlugin(deviceConfiguration(), std::move(prepareMidi))) {
    setLastPluginError(bridge.getLastError());
    bridge.unloadPlugin();
    suspendProcessing(false);
    return false;
  }

  suspendProcessing(false);
  setLastPluginError({});
  LOG_DEBUG("Plugin loaded in worker: " + description.name);

  return true;
}

PluginBridge::BlockResult AudioEngine::renderPluginBlock(
    MidiPlayer &player, MidiPlayer::ProcessMode mode, juce::AudioBuffer<float> &buffer,
    juce::MidiBuffer &midiMessages, double sampleRate) {
  midiMessages.clear();
  buffer.clear();

  if (!bridge.isPluginLoaded()) {
    if (player.getPlaying()) {
      player.setPlaying(false);
      setLastPluginError(L"插件未加载。");
    }
    return PluginBridge::BlockResult::workerFailed;
  }

  const int totalSamples = buffer.getNumSamples();
  player.processBlock(midiMessages, totalSamples, mode);
  auto next = midiMessages.cbegin();
  for (int offset = 0; offset < totalSamples;) {
    const int chunkSamples = pluginBlockLength(
        next, midiMessages.cend(), offset,
        PluginBridge::getSharedBlockChunkSize(totalSamples, offset));
    if (chunkSamples == 0)
      return PluginBridge::BlockResult::midiTooDense;
    juce::AudioBuffer<float> chunk(buffer.getArrayOfWritePointers(),
                                   buffer.getNumChannels(), offset,
                                   chunkSamples);
    const auto rendered = bridge.processBlock(
        midiMessages, chunk, sampleRate, offset, player.getMusicalPosition(offset));
    if (rendered != PluginBridge::BlockResult::rendered) {
      if (bridge.getStatus() == PluginBridge::BridgeStatus::crashed) {
        player.setPlaying(false);
        setLastPluginError(bridge.getLastError());
      }
      return rendered;
    }
    offset += chunkSamples;
  }

  return PluginBridge::BlockResult::rendered;
}

void AudioEngine::flushPluginStateBeforeUnload() {
  if (!bridge.isPluginLoaded())
    return;

  const double sampleRate = deviceSampleRate.load();
  const int flushBlockSize = juce::jlimit(1, 512, deviceBlockSize.load());
  juce::AudioBuffer<float> buffer(PluginBridge::SharedBlockLayout::maxChannels,
                                  flushBlockSize);
  juce::MidiBuffer midi;

  for (int channel = 1; channel <= 16; ++channel) {
    midi.addEvent(juce::MidiMessage::controllerEvent(channel, 64, 0), 0);
    midi.addEvent(juce::MidiMessage::controllerEvent(channel, 123, 0), 0);
    midi.addEvent(juce::MidiMessage::controllerEvent(channel, 120, 0), 0);
  }

  buffer.clear();
  if (bridge.processBlock(midi, buffer, sampleRate) != PluginBridge::BlockResult::rendered)
    return;

  for (int i = 0; i < 3 && bridge.isPluginLoaded(); ++i) {
    midi.clear();
    buffer.clear();
    if (bridge.processBlock(midi, buffer, sampleRate) != PluginBridge::BlockResult::rendered)
      return;
  }
}
