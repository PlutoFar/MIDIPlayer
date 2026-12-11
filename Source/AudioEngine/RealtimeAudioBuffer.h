#pragma once
#include <juce_audio_basics/juce_audio_basics.h>
#include <algorithm>
#include <vector>

// Ownership: 预分配立体声音频存储；渲染线程为唯一生产方，设备回调为唯一消费方。
// Preconditions: `prepare` 仅在双方停止后调用；读写期间容量固定。
class RealtimeAudioBuffer {
public:
  void prepare(int capacity) {
    audio.setSize(2, capacity + 1);
    revisions.resize(static_cast<size_t>(capacity + 1));
    fifo.setTotalSize(capacity + 1);
    fifo.reset();
  }
  int freeSamples() const { return fifo.getFreeSpace(); }
  void write(const juce::AudioBuffer<float> &source, uint32_t musicRevision) {
    const auto region = fifo.write(source.getNumSamples());
    // 清理块和暂停静音不推进乐曲。与音频一起发布代次，允许设备只消费半个块。
    std::fill_n(revisions.begin() + region.startIndex1, region.blockSize1, musicRevision);
    std::fill_n(revisions.begin() + region.startIndex2, region.blockSize2, musicRevision);
    for (int ch = 0; ch < 2; ++ch) {
      audio.copyFrom(ch, region.startIndex1, source, ch, 0, region.blockSize1);
      audio.copyFrom(ch, region.startIndex2, source, ch, region.blockSize1, region.blockSize2);
    }
  }
  // 双方都已停下。定位后队列中仍可能有上一首的帧，只有当前游标产生的帧需要回退。
  int discard(uint32_t revision) {
    const auto region = fifo.read(fifo.getNumReady());
    const auto count = [&](int start, int length) {
      const auto first = revisions.begin() + start;
      return static_cast<int>(std::count(first, first + length, revision));
    };
    return count(region.startIndex1, region.blockSize1) +
           count(region.startIndex2, region.blockSize2);
  }
  int read(juce::AudioBuffer<float> &destination) {
    destination.clear();
    const auto region = fifo.read(destination.getNumSamples());
    for (int ch = 0; ch < juce::jmin(2, destination.getNumChannels()); ++ch) {
      destination.copyFrom(ch, 0, audio, ch, region.startIndex1, region.blockSize1);
      destination.copyFrom(ch, region.blockSize1, audio, ch, region.startIndex2, region.blockSize2);
    }
    return region.blockSize1 + region.blockSize2;
  }
private:
  juce::AbstractFifo fifo{1};
  std::vector<uint32_t> revisions;
  juce::AudioBuffer<float> audio;
};
