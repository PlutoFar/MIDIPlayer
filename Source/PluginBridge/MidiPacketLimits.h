#pragma once

#include <juce_core/juce_core.h>

namespace PluginBridge {

struct MidiPacketLimits {
  static constexpr int maxPacketBytes = 8192;
  static constexpr int eventHeaderBytes = sizeof(int) * 2;
  static constexpr int maxEventBytes = maxPacketBytes - eventHeaderBytes;
  // JUCE 8 MidiEventList::toEventList 在参数映射前按消息计数。
  static constexpr int maxEventsPerBlock = 2048;
};

inline juce::String midiDensityError() {
  return juce::String(L"同一采样位置的 MIDI 消息超过 VST3 处理上限（") +
         juce::String(MidiPacketLimits::maxEventsPerBlock) + L" 条）。";
}

inline juce::String midiEventTooLargeError() {
  return juce::String(L"单条 MIDI 事件超过插件传输上限（") +
         juce::String(MidiPacketLimits::maxEventBytes) + L" 字节）。";
}

} // namespace PluginBridge
