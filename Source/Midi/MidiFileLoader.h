#pragma once
#include "../PluginBridge/MidiPacketLimits.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace midi_file_detail {

inline bool hasUsableMetaPayload(const juce::MidiMessage &message, bool atTrackEnd) {
  const auto *data = message.getRawData();
  const int size = message.getRawDataSize();
  if (size < 3)
    return false;
  const auto length = juce::MidiMessage::readVariableLengthValue(data + 2, size - 2);
  if (!length.isValid() || length.value != size - 2 - length.bytesUsed)
    return false;

  const auto *payload = data + 2 + length.bytesUsed;
  switch (message.getMetaEventType()) {
  case 0x2f:
    return atTrackEnd && length.value == 0;
  case 0x51:
    return length.value == 3 && juce::ByteOrder::bigEndian24Bit(payload) != 0;
  case 0x58:
    return length.value == 4 && payload[0] != 0 &&
           payload[1] < std::numeric_limits<int>::digits;
  default:
    return true;
  }
}

struct TrackEvent {
  const juce::MidiMessage *message;
  int track;
};

// 仅交换同一时刻、同通道、同音高的事件位置，无关消息保持原顺序。
inline void orderCoincidentNotes(std::vector<TrackEvent> &events, size_t start, size_t end,
                                 std::vector<size_t> &noteSlots, std::vector<TrackEvent> &ordered) {
  const auto key = [&](size_t index) {
    const auto &message = *events[index].message;
    return message.getChannel() * 128 + message.getNoteNumber();
  };
  noteSlots.clear();
  for (size_t index = start; index < end; ++index)
    if (events[index].message->isNoteOnOrOff())
      noteSlots.push_back(index);
  std::stable_sort(noteSlots.begin(), noteSlots.end(),
                   [&](size_t a, size_t b) { return key(a) < key(b); });
  for (auto first = noteSlots.begin(); first != noteSlots.end();) {
    auto last = first + 1;
    while (last != noteSlots.end() && key(*last) == key(*first))
      ++last;
    const int firstTrack = events[*first].track;
    if (std::any_of(first + 1, last, [&](size_t index) { return events[index].track != firstTrack; })) {
      ordered.clear();
      for (auto slot = first; slot != last; ++slot)
        if (events[*slot].message->isNoteOff())
          ordered.push_back(events[*slot]);
      for (auto slot = first; slot != last; ++slot)
        if (events[*slot].message->isNoteOn())
          ordered.push_back(events[*slot]);
      for (auto slot = first; slot != last; ++slot)
        events[*slot] = ordered[static_cast<size_t>(slot - first)];
    }
    first = last;
  }
}

} // namespace midi_file_detail

// Responsibilities: 完整读取并验证 MIDI 文件，输出秒级序列；不修改播放或界面状态。
// Concurrency: 调用方在工作线程解析；结果成功后才发布给播放器。
inline juce::Result readMidiSequence(const juce::File &file,
                                     std::unique_ptr<juce::MidiMessageSequence> &sequence) {
  if (!file.hasFileExtension("mid;midi"))
    return juce::Result::fail(L"请选择 .mid 或 .midi 文件。");
  auto input = file.createInputStream();
  if (input == nullptr)
    return juce::Result::fail(L"无法读取 MIDI 文件: " + file.getFullPathName());
  juce::MidiFile midi;
  if (!midi.readFrom(*input, false) || midi.getNumTracks() == 0)
    return juce::Result::fail(L"MIDI 文件格式无效: " + file.getFullPathName());

  const auto timeFormat = midi.getTimeFormat();
  if (timeFormat == 0)
    return juce::Result::fail(L"MIDI 文件的每四分音符 tick 数必须大于 0: " + file.getFullPathName());
  if (timeFormat < 0) {
    const auto division = static_cast<juce::uint16>(timeFormat);
    const int frames = 256 - (division >> 8);
    if ((frames != 24 && frames != 25 && frames != 29 && frames != 30) || (division & 0xff) == 0)
      return juce::Result::fail(L"MIDI 文件的 SMPTE 时间分辨率无效: " + file.getFullPathName());
  }

  std::vector<midi_file_detail::TrackEvent> events;
  for (int i = 0; i < midi.getNumTracks(); ++i) {
    const auto *track = midi.getTrack(i);
    const int last = track->getNumEvents() - 1;
    const auto invalidTrack = [&] {
      return juce::Result::fail(L"MIDI 文件的第 " + juce::String(i + 1) +
                                L" 轨数据不完整或格式无效: " + file.getFullPathName());
    };
    // JUCE 会返回截断轨道的前缀。标准轨道以零长度的 End-of-Track 消息结束。
    if (last < 0 || !track->getEventPointer(last)->message.isEndOfTrackMetaEvent())
      return invalidTrack();
    for (int j = 0; j <= last; ++j) {
      const auto &message = track->getEventPointer(j)->message;
      if (message.isMetaEvent()) {
        // 时间换算和拍号读取使用固定长度字段，需要先验证元事件的数据长度。
        if (!midi_file_detail::hasUsableMetaPayload(message, j == last))
          return invalidTrack();
      } else if (message.getRawDataSize() > PluginBridge::MidiPacketLimits::maxEventBytes) {
        return juce::Result::fail(PluginBridge::midiEventTooLargeError() + L" 文件: " +
                                  file.getFullPathName() + L"，事件大小: " +
                                  juce::String(message.getRawDataSize()) + L" 字节");
      }
      events.push_back({&message, i});
    }
  }
  midi.convertTimestampTicksToSeconds();
  for (const auto &event : events) {
    const auto time = event.message->getTimeStamp();
    if (!std::isfinite(time) || time < 0.0)
      return juce::Result::fail(L"MIDI 文件包含无效事件时间: " + file.getFullPathName());
  }
  std::stable_sort(events.begin(), events.end(), [](const auto &a, const auto &b) {
    return a.message->getTimeStamp() < b.message->getTimeStamp();
  });

  auto parsed = std::make_unique<juce::MidiMessageSequence>();
  std::vector<size_t> noteSlots;
  std::vector<midi_file_detail::TrackEvent> orderedNotes;
  for (size_t start = 0; start < events.size();) {
    const double time = events[start].message->getTimeStamp();
    size_t end = start + 1;
    while (end < events.size() && events[end].message->getTimeStamp() == time)
      ++end;
    if (end > start + 1)
      midi_file_detail::orderCoincidentNotes(events, start, end, noteSlots, orderedNotes);
    for (; start < end; ++start)
      parsed->addEvent(*events[start].message);
  }
  parsed->updateMatchedPairs();

  double eventTime = -1.0;
  int eventsAtTime = 0;
  for (const auto *event : *parsed) {
    const auto &message = event->message;
    if (message.isMetaEvent())
      continue;
    if (message.getTimeStamp() != eventTime) {
      eventTime = message.getTimeStamp();
      eventsAtTime = 0;
    }
    if (++eventsAtTime > PluginBridge::MidiPacketLimits::maxEventsPerBlock)
      return juce::Result::fail(PluginBridge::midiDensityError() + L" 文件: " + file.getFullPathName());
  }
  sequence = std::move(parsed);
  return juce::Result::ok();
}
