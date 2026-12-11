#include "TestHarness.h"
#include "Core/Core.h"
#include "Playlist/PlaylistManager.h"
#include "Utils/UserSettings.h"
#include <optional>

namespace miditest {
namespace {

std::wstring pathOf(const juce::File &file) {
  return file.getFullPathName().toWideCharPointer();
}

bool writeMidi(const juce::File &file) {
  juce::MidiMessageSequence track;
  track.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8)100));
  track.addEvent(juce::MidiMessage::noteOff(1, 60), 480.0);
  juce::MidiFile midi;
  midi.setTicksPerQuarterNote(480);
  midi.addTrack(track);
  auto stream = file.createOutputStream();
  return stream != nullptr && midi.writeTo(*stream);
}

std::optional<bool> openAndWait(midi::Core &core, const juce::File &file) {
  auto result = std::make_shared<std::optional<bool>>();
  if (!core.openMidi(pathOf(file), [result](bool loaded) { *result = loaded; }))
    return std::nullopt;
  const auto started = juce::Time::getMillisecondCounter();
  while (!result->has_value() &&
         juce::Time::getMillisecondCounter() - started < 5000)
    juce::MessageManager::getInstance()->runDispatchLoopUntil(5);
  return *result;
}

} // namespace

int runCoreTests() {
  int failures = 0;
  const TestDirectory directory;
  UserSettings settings(directory.path.getChildFile("Settings.xml"));
  settings.finishPersistence();
  midi::Core core(settings);
  const auto first = directory.path.getChildFile(juce::String(L"曲目一.mid"));
  const auto second = directory.path.getChildFile(juce::String(L"曲目二.mid"));
  const auto third = directory.path.getChildFile(juce::String(L"曲目三.mid"));
  if (!writeMidi(first) || !writeMidi(second) || !writeMidi(third))
    throw std::runtime_error("Could not create MIDI fixtures");

  expect(failures, core.addFilesToPlaylist({pathOf(first), pathOf(second),
                                          pathOf(third), pathOf(second)}) == 3,
         "playlist should reject duplicate additions");
  const auto initial = core.playlistState();
  if (initial.tracks.size() != 3)
    return failures + 1;
  const auto firstId = initial.tracks[0].id;
  const auto secondId = initial.tracks[1].id;
  expect(failures, core.state().playlist.hasAvailableTracks &&
                       !core.state().transport.hasSequence,
         "available export sources must be published before a realtime sequence is loaded");
  expect(failures, openAndWait(core, second) == true,
         "a valid MIDI should publish through the background command");
  expect(failures, core.state().transport.hasSequence &&
                       core.playlistState().currentTrackIndex == 1,
         "loading should publish sequence and playlist selection");
  core.play();
  expect(failures, !core.state().transport.playing,
         "playback should require an instrument");

  expect(failures, core.moveTrack(firstId, 2) && core.removeTrack(firstId),
         "a delete issued with the original identity should survive reorder");
  auto snapshot = core.playlistState();
  expect(failures, snapshot.tracks.size() == 2 &&
                       snapshot.tracks[0].id == secondId &&
                       snapshot.currentTrackIndex == 0,
         "reorder and deletion should preserve the current track");

  const auto invalid = directory.path.getChildFile("invalid.mid");
  if (!invalid.replaceWithText("broken MIDI"))
    throw std::runtime_error("Could not create invalid MIDI fixture");
  expect(failures, openAndWait(core, invalid) == false,
         "an invalid MIDI should complete with failure");
  const auto afterFailure = core.state();
  expect(failures, afterFailure.transport.hasSequence &&
                       afterFailure.transport.currentTrackIndex == 0 &&
                       !afterFailure.transport.lastError.empty() && core.pluginError().empty(),
         "MIDI errors should preserve the loaded selection and stay in transport");
  expect(failures, openAndWait(core, invalid) == false &&
                       core.state().transport.errorRevision == afterFailure.transport.errorRevision + 1,
         "two attempts to open the same broken file should publish distinct failures");

  const auto playlistFile = directory.path.getChildFile("playlist.json");
  expect(failures, core.saveList(pathOf(playlistFile)) &&
                       !core.playlistState().hasUnsavedChanges,
         "successful save should publish the saved playlist state");
  expect(failures, core.loadList(pathOf(playlistFile)) &&
                       !core.removeTrack(secondId),
         "an identity from the previous list should never delete a reloaded row");

  const auto duplicateList = directory.path.getChildFile("duplicates.json");
  PlaylistManager::Tracks duplicates;
  duplicates.add({second, "second", true});
  duplicates.add({third, "third", true});
  duplicates.add({second, "second", true});
  if (PlaylistManager::write(duplicateList, duplicates).failed() ||
      !core.loadList(pathOf(duplicateList)))
    throw std::runtime_error("Could not create playlist with repeated paths");
  snapshot = core.playlistState();
  expect(failures, snapshot.currentTrackIndex == 0,
         "the first occurrence should bind to the previously selected file");
  if (snapshot.tracks.size() != 3)
    return failures + 1;
  expect(failures, core.moveTrack(snapshot.tracks[0].id, 2) &&
                       core.saveList(pathOf(duplicateList)) &&
                       core.loadList(pathOf(duplicateList)) &&
                       core.currentTrackIndex() == 2,
         "reload should rebind to the same occurrence of a repeated file");
  expect(failures, core.loadList(pathOf(playlistFile)) &&
                       core.currentTrackIndex() == -1 && core.state().transport.hasSequence,
         "if the selected occurrence disappears, keep the sequence without a row binding");
  expect(failures, openAndWait(core, second) == true,
         "opening the source explicitly should bind its current playlist row");
  snapshot = core.playlistState();
  if (snapshot.tracks.empty())
    return failures + 1;
  expect(failures, core.removeTrack(snapshot.tracks[0].id) &&
                       !core.state().transport.hasSequence,
         "removing the current track should clear its playback sequence");

  const auto movedThird = third.withFileExtension(".moved");
  if (!third.moveFileTo(movedThird))
    throw std::runtime_error("Could not move MIDI fixture");
  expect(failures, core.exportPlaylistState().tracks.empty() &&
                       !core.state().playlist.hasAvailableTracks,
         "a file moved after insertion must be excluded from export selection");
  if (!movedThird.moveFileTo(third))
    throw std::runtime_error("Could not restore MIDI fixture");
  expect(failures, core.refreshTrack(0).wasOk() && core.state().playlist.hasAvailableTracks,
         "refreshing a restored MIDI must make it selectable without loading the sequence");

  PlaylistManager order;
  PlaylistManager::Tracks entries;
  entries.add({first, "A", true});
  entries.add({second, "B", false});
  entries.add({third, "C", true});
  order.replace(std::move(entries));
  using Advance = PlaylistManager::Advance;
  expect(failures, order.playbackCandidates(0, Advance::next) == std::vector<int>({1, 2}) &&
                       order.playbackCandidates(0, Advance::natural) == std::vector<int>({1, 2}) &&
                       order.playbackCandidates(2, Advance::previous) == std::vector<int>({1, 0}) &&
                       order.playbackCandidates(2, Advance::next).empty(),
         "sequential navigation must keep looking beyond an unavailable row up to its boundary");
  order.setPlaybackMode(midi::PlaybackMode::LoopList);
  expect(failures, order.playbackCandidates(2, Advance::natural) == std::vector<int>({0, 1, 2}),
         "loop navigation must wrap and visit each candidate exactly once");
  order.setPlaybackMode(midi::PlaybackMode::LoopSingle);
  expect(failures, order.playbackCandidates(1, Advance::natural) == std::vector<int>({1}) &&
                       order.playbackCandidates(1, Advance::next) == std::vector<int>({1, 2, 0}) &&
                       order.playbackCandidates(2, Advance::previous) == std::vector<int>({1, 0, 2}),
         "single-track loop must preserve normal repeats and provide manual recovery candidates");
  order.setPlaybackMode(midi::PlaybackMode::Shuffle);
  const auto shuffled = order.playbackCandidates(0, Advance::next);
  expect(failures, shuffled == std::vector<int>({1, 2, 0}) ||
                       shuffled == std::vector<int>({2, 1, 0}),
         "shuffle must try all alternatives once before repeating the current track");
  return failures;
}

} // namespace miditest
