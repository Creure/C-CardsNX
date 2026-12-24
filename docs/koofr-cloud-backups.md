# Koofr Cloud Save Backups

## Overview

CardsNX can upload a Nintendo Switch title's save data to Koofr and restore a selected ZIP backup. Backups are organized by title ID and console user ID, and each backup is timestamped so users can keep several restore points for the same game and profile.

The backup archive contains the save files and a `manifest.json` with the format identifier, title ID, user ID, game and profile names, creation time, and file paths and sizes. Restore checks that the archive is a supported CardsNX save and belongs to the selected title and user. It does not compare a content hash or require the ZIP's file list to equal the manifest's optional file list. This avoids rejecting valid archives when archive metadata differs; it does not authenticate archive contents.

Downloaded ZIPs and extraction staging files are temporary. Scoped cleanup removes them after upload or restore finishes, including error paths. Restore applies files directly to the selected save; it does not retain a second local copy of the prior save.

## Main API

`projects/cards/src/KoofrBackup.hpp` exposes the backup operations:

```cpp
Outcome listBackups(std::uint64_t titleId, AccountUidLike uid,
                    std::vector<BackupFile>& out,
                    std::atomic<bool>* cancelRequested = nullptr);

Outcome uploadSave(std::uint64_t titleId, AccountUidLike uid,
                   const std::string& gameName,
                   const std::string& profileName, Progress& progress,
                   std::atomic<bool>* cancelRequested = nullptr,
                   std::atomic<bool>* canCancel = nullptr);

Outcome restoreSave(std::uint64_t titleId, AccountUidLike uid,
                    const BackupFile& backup, Progress& progress,
                    std::atomic<bool>* cancelRequested = nullptr,
                    std::atomic<bool>* canCancel = nullptr);
```

`listBackups` discovers ZIP files in the remote title/user directory and returns their names, timestamps, and sizes for the selection UI. `uploadSave` mounts the selected save, writes a timestamped ZIP and manifest, then uploads the archive. `restoreSave` downloads the chosen archive, extracts it into temporary staging, validates its identity, and applies the contained files.

## Example: restoring a selected backup

The UI hands the selected `BackupFile` to the restore operation and provides atomic progress and cancellation state:

```cpp
cards::koofr::Progress progress{0};
std::atomic<bool> cancelRequested{false};
std::atomic<bool> canCancel{true};

const auto outcome = cards::koofr::restoreSave(
    selectedTitleId, selectedUser, selectedBackup,
    progress, &cancelRequested, &canCancel);

if (!outcome.ok)
    showBackupError(outcome.message);
```

The details window uses the same operation result to show success or a readable failure message, while the progress value drives the centered progress indicator. The backup list retains each timestamped remote ZIP as a separate restore choice.

## Validation and temporary file cleanup

The archive check accepts only the CardsNX manifest format and matching title/user identity. Paths are checked before extraction to prevent entries from escaping the staging directory. Manifest file sizes and content hashes are not used as restore gates.

Temporary resources use scope-bound cleanup:

```cpp
struct RemoveFileOnExit {
    std::string path;
    ~RemoveFileOnExit() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};
```

The same pattern removes the extraction directory. This makes cleanup run after successful completion and when an operation returns early or throws.

## Credentials and service

Koofr credentials are configured in CardsNX and saved through `saveCredentials`. Use a Koofr application-specific password for the integration; do not use your regular Koofr account password. Koofr's official guide is [How to generate an application-specific password](https://koofr.eu/help/linking-koofr-with-desktops/how-to-generate-an-application-specific-password-in-koofr/). In Koofr, open your profile menu, go to **Preferences > Password**, then generate a password under **App passwords**. Enter your Koofr account email and the generated application password in C-CardsNX. Keep credentials private and revoke the app password in Koofr if it is exposed.

## Project license

The repository includes the GNU General Public License v3.0 in [`LICENSE`](../LICENSE). This is a copyleft license suitable for a community-maintained, modified distribution of this existing open-source project. Preserve the license and existing copyright notices when redistributing source or binaries.
