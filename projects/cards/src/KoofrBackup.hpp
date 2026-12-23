#pragma once

#include "Library.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace cards::koofr {

struct Credentials {
    std::string email;
    std::string appPassword;
    bool configured() const { return !email.empty() && !appPassword.empty(); }
};

struct BackupFile {
    std::string name;
    std::int64_t modified = 0;
    std::uint64_t size = 0;
};

struct Outcome {
    bool ok = false;
    long httpStatus = 0;
    std::string message;
};

using Progress = std::atomic<unsigned>;

Credentials loadCredentials();
bool saveCredentials(const Credentials& credentials, std::string& error);
Outcome testConnection(std::atomic<bool>* cancelRequested = nullptr);
Outcome listBackups(std::uint64_t titleId, AccountUidLike uid, std::vector<BackupFile>& out,
                    std::atomic<bool>* cancelRequested = nullptr);
Outcome uploadSave(std::uint64_t titleId, AccountUidLike uid, const std::string& gameName,
                   const std::string& profileName, Progress& progress,
                   std::atomic<bool>* cancelRequested = nullptr,
                   std::atomic<bool>* canCancel = nullptr);
Outcome restoreSave(std::uint64_t titleId, AccountUidLike uid, const BackupFile& backup, Progress& progress,
                    std::atomic<bool>* cancelRequested = nullptr,
                    std::atomic<bool>* canCancel = nullptr);

} // namespace cards::koofr
