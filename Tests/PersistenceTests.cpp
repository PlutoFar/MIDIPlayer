#include "TestHarness.h"

#include "Playlist/PlaylistManager.h"
#include "Utils/UserSettings.h"

namespace miditest {

int runPersistenceTests() {
  int failures = 0;
  const auto tempDir =
      juce::File::getSpecialLocation(juce::File::tempDirectory)
          .getChildFile("midi-player-persistence-tests-" +
                        juce::Uuid().toString());
  expect(failures, tempDir.createDirectory(),
         "persistence test directory should exist");

  const auto first = tempDir.getChildFile("first.mid");
  const auto missing = tempDir.getChildFile("offline-network-track.midi");
  first.replaceWithText("MThd");
  missing.replaceWithText("MThd");

  PlaylistManager source;
  expect(failures, source.addFile(first).wasOk(),
         "playlist should accept an available MIDI file");
  expect(failures, source.addFile(missing).wasOk(),
         "playlist should accept a second available MIDI file");
  const auto playlistFile = tempDir.getChildFile(juce::String(L"曲目列表.json"));
  const auto playlistNeighbour = tempDir.getChildFile(juce::String(L"曲目列表.json.tmp"));
  expect(failures, playlistNeighbour.replaceWithText("user file"),
         "playlist test should create an unrelated .tmp file");
  const auto savedRevision = source.getRevision();
  expect(failures, PlaylistManager::write(playlistFile, source.getTracks()).wasOk(),
         "playlist JSON should save atomically");
  expect(failures, playlistNeighbour.loadFileAsString() == "user file",
         "playlist save should preserve an adjacent .tmp file");
  expect(failures, source.addFile(playlistFile).failed() && source.size() == 2,
         "import should reject an existing file with an unsupported extension");
  expect(failures, source.addFile(first, true).wasOk(),
         "existing playlist data can contain repeated paths");
#if JUCE_WINDOWS
  {
    juce::FileOutputStream openTarget(playlistFile);
    expect(failures, openTarget.openedOk(),
           "playlist test should deny replacing the existing target");
    const auto failedSave = PlaylistManager::write(playlistFile, source.getTracks());
    expect(failures, failedSave.failed() &&
                         failedSave.getErrorMessage().contains(playlistFile.getFullPathName()),
           "a locked playlist replacement should report the target and leave it readable");
  }
#endif
  source.markSaved(savedRevision);
  expect(failures, source.hasChanges(),
         "completion of an older save should preserve later playlist edits");
  expect(failures, missing.deleteFile(),
         "test should make one persisted track unavailable");
  expect(failures,
         source.refreshTrack(1).failed() && !source.getTracks()[1].available,
         "refresh should report a missing file and mark its row unavailable");

  PlaylistManager restored;
  PlaylistManager::Tracks tracks;
  expect(failures, PlaylistManager::read(playlistFile, tracks).wasOk(),
         "playlist JSON should load when a track is unavailable");
  restored.replace(tracks);
  expect(failures, restored.size() == 2,
         "playlist load should preserve unavailable track entries");
  const auto *offlineTrack = restored.getTrack(1);
  expect(failures,
         offlineTrack != nullptr && offlineTrack->file == missing &&
             !offlineTrack->available,
         "playlist should preserve the original path and availability state");
  expect(failures, !restored.hasChanges(),
         "loaded playlist should start without unsaved changes");

  missing.replaceWithText("MThd");
  expect(failures, restored.refreshTrack(1).wasOk(),
         "refresh should recover a track after its path becomes available");
  expect(failures,
         restored.getTrack(1) != nullptr && restored.getTrack(1)->available,
         "refresh should publish recovered availability");

  const auto malformed = tempDir.getChildFile("malformed.json");
  malformed.replaceWithText("{\"version\":1,\"tracks\":[42]}");
  expect(failures, PlaylistManager::read(malformed, tracks).failed(),
         "playlist should reject non-string track entries");
  expect(failures, tracks.size() == 2,
         "failed playlist parsing should preserve the previous result");

  const auto duplicates = tempDir.getChildFile("duplicate-rows.json");
  expect(failures, PlaylistManager::write(duplicates, source.getTracks()).wasOk() &&
                       PlaylistManager::read(duplicates, tracks).wasOk(),
         "duplicate paths in saved playlists should round-trip");
  restored.replace(std::move(tracks));
  expect(failures, restored.size() == 3 &&
                       restored.getTrack(0)->file == restored.getTrack(2)->file &&
                       restored.getTrack(0)->id != restored.getTrack(2)->id,
         "duplicate paths should receive distinct session identities");
  restored.setTrackAvailable(0, false);
  restored.setTrackAvailable(2, false);
  expect(failures, restored.refreshTrack(0).wasOk() && restored.getTrack(0)->available &&
                       restored.getTrack(2)->available && !restored.hasChanges(),
         "a path refresh must restore all duplicate rows without editing the playlist");

  const auto settingsFile = tempDir.getChildFile("Settings.xml");
  const auto settingsNeighbour = tempDir.getChildFile("Settings.xml.tmp");
  expect(failures, settingsNeighbour.replaceWithText("user settings file"),
         "settings test should create an unrelated .tmp file");
  settingsFile.replaceWithText("<broken");
  {
    UserSettings settings(settingsFile);
    expect(failures, !settingsFile.existsAsFile(),
           "corrupt settings should be moved before defaults are used");
    expect(failures, settings.getLastLoadError().contains("quarantined"),
           "settings should expose the corrupt-file quarantine result");
    expect(failures, settings.getMasterVolume() == 0.8f,
           "settings should use defaults after corrupt input is quarantined");
    settings.setMasterVolume(0.57f);
    settings.setMasterVolume(0.0f);
  }

  juce::Array<juce::File> quarantined;
  tempDir.findChildFiles(quarantined, juce::File::findFiles, false,
                         "Settings.xml.corrupt-*");
  expect(failures, quarantined.size() == 1,
         "settings quarantine should retain exactly one recoverable source file");
  expect(failures, settingsFile.existsAsFile(),
         "settings destructor should save fresh defaults after quarantine");

  {
    UserSettings settings(settingsFile);
    expect(failures, settings.getMasterVolume() == 0.0f &&
                         std::abs(settings.getUnmutedVolume() - 0.57f) < 0.0001f,
           "muting should preserve the last audible level across restarts");
    expect(failures, settings.getBaseUIFontSize() == 14.0f,
           "UI font size should default to 14");
    expect(failures, settings.getUIFontSize() == 16.0f,
           "Effective UI font size should migrate the old default to 16");
    expect(failures, settings.getPlaylistRowSpacingAutomatic() &&
                         settings.getPlaylistManualRowHeight() == 48,
           "playlist row spacing should default to automatic with a 48-pixel "
           "manual value");
    expect(failures,
           settings.getDialogMaterialType() == WindowMaterial::Type::Acrylic &&
               settings.getDialogMaterialOpacity() == 0.78f &&
               settings.getDialogMaterialStrength() == 24,
           "dialog materials should default to Acrylic with balanced values");
    settings.setBaseUIFontSize(30.0f);
    expect(failures, settings.getBaseUIFontSize() == 20.0f,
           "UI font size should clamp to the supported maximum");
    settings.setBaseUIFontSize(18.0f);
    settings.setDialogMaterialType(WindowMaterial::Type::Aero);
    settings.setDialogMaterialOpacity(0.1f);
    settings.setDialogMaterialStrength(80);
    settings.setPlaylistRowSpacingAutomatic(false);
    settings.setPlaylistManualRowHeight(84);
    expect(failures, settings.save(), "UI font size should save");
  }
  {
    UserSettings settings(settingsFile);
    expect(failures, settings.getBaseUIFontSize() == 18.0f,
           "UI font size should persist");
    expect(failures, settings.getUIFontSize() == 18.0f,
           "Effective UI font size should preserve a larger configured value");
    expect(failures,
           settings.getDialogMaterialType() ==
                   WindowMaterial::Type::Aero &&
               settings.getDialogMaterialOpacity() == 0.25f &&
               settings.getDialogMaterialStrength() == 50 &&
               !settings.getPlaylistRowSpacingAutomatic() &&
               settings.getPlaylistManualRowHeight() == 84,
           "dialog material settings should persist with range clamping");
    settings.setPlaylistManualRowHeight(200);
    expect(failures, settings.getPlaylistManualRowHeight() == 96,
           "manual playlist row height should clamp to the supported maximum");
    settings.setUIFontSize(30.0f);
    expect(failures, settings.getUIFontSize() == 22.0f,
           "Effective UI font size should clamp to the supported maximum");
    settings.setUIFontSize(8.0f);
    expect(failures, settings.getUIFontSize() == 14.0f,
           "Effective UI font size should clamp to the supported minimum");
    expect(failures, settings.save(), "UI font size should save");
  }
  {
    UserSettings settings(settingsFile);
    expect(failures, settings.getUIFontSize() == 14.0f,
           "Effective UI font size should persist independently");
    settings.setUIFontSize(8.0f);
    expect(failures, settings.getUIFontSize() == 14.0f,
           "Effective UI font size should clamp to the supported minimum");
  }
  expect(failures, settingsNeighbour.loadFileAsString() == "user settings file",
         "settings save should preserve an adjacent .tmp file");

  const auto invalidTarget = tempDir.getChildFile("Directory.xml");
  expect(failures, invalidTarget.createDirectory().wasOk(),
         "settings test should create a directory where the target file belongs");
  {
    UserSettings settings(invalidTarget);
    const auto failedSave = settings.saveDetailed();
    expect(failures, failedSave.failed() && invalidTarget.isDirectory() &&
                         failedSave.getErrorMessage() == settings.getLastSaveError(),
           "settings should report failed replacement and preserve the target directory");
    settings.finishPersistence();
  }
  expect(failures, tempDir.findChildFiles(juce::File::findFiles, false, "*_temp*").isEmpty(),
         "atomic saves should remove their temporary files after success or failure");

  tempDir.deleteRecursively();
  return failures;
}

} // namespace miditest
