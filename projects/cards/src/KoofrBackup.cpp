#include "KoofrBackup.hpp"

#include <switch.h>
#include <switchu/tls_roots.hpp>
#include <curl/curl.h>
#include <minizip/zip.h>
#include <minizip/unzip.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace cards::koofr {
namespace {
struct RemoveFileOnExit {
    std::string path;
    ~RemoveFileOnExit() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }
};
struct RemoveDirectoryOnExit {
    std::string path;
    ~RemoveDirectoryOnExit() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

using Json = nlohmann::json;
constexpr const char* kEndpoint = "https://app.koofr.net";
constexpr const char* kCredentialsPath = "sdmc:/config/CardsNX/koofr.json";
constexpr const char* kTempRoot = "sdmc:/config/CardsNX/koofr-tmp";
constexpr const char* kDebugLogPath = "sdmc:/config/CardsNX/koofr-debug.log";
std::mutex g_debugLogMutex;

// The Switch crash report does not include source lines. Keep a small breadcrumb
// trail on the SD card so the last completed Koofr step identifies the failing
// call. This deliberately accepts only fixed stage labels and never logs data.
void logStage(const char* stage) noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_debugLogMutex);
        std::error_code ec;
        std::filesystem::create_directories("sdmc:/config/CardsNX", ec);
        if (ec) return;
        FILE* file = std::fopen(kDebugLogPath, "ab");
        if (!file) return;
        std::fprintf(file, "%s\n", stage ? stage : "unknown");
        std::fclose(file);
    } catch (...) {}
}
void logCount(const char* label, std::size_t count) noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_debugLogMutex);
        FILE* file = std::fopen(kDebugLogPath, "ab");
        if (!file) return;
        std::fprintf(file, "%s:%llu\n", label ? label : "count",
                     static_cast<unsigned long long>(count));
        std::fclose(file);
    } catch (...) {}
}
void logResult(const char* label, Result result) noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_debugLogMutex);
        std::error_code ec;
        std::filesystem::create_directories("sdmc:/config/CardsNX", ec);
        if (ec) return;
        FILE* file = std::fopen(kDebugLogPath, "ab");
        if (!file) return;
        std::fprintf(file, "%s:0x%08X\n", label ? label : "result",
                     static_cast<unsigned>(result));
        std::fclose(file);
    } catch (...) {}
}
void logRestoreFile(const char* label, const std::string& path, std::uint64_t size,
                    Result result, std::uint64_t filesDone, std::uint64_t bytesDone) noexcept {
    try {
        std::array<char, 256> safePath{};
        const std::size_t count = std::min(path.size(), safePath.size() - 1);
        for (std::size_t i = 0; i < count; ++i) {
            const unsigned char c = static_cast<unsigned char>(path[i]);
            safePath[i] = c >= 0x20 && c != 0x7F ? static_cast<char>(c) : '_';
        }
        std::lock_guard<std::mutex> lock(g_debugLogMutex);
        std::error_code ec;
        std::filesystem::create_directories("sdmc:/config/CardsNX", ec);
        if (ec) return;
        FILE* file = std::fopen(kDebugLogPath, "ab");
        if (!file) return;
        std::fprintf(file,
                     "%s:path=%s:size=%llu:result=0x%08X:module=%u:description=%u:files_done=%llu:bytes_done=%llu\n",
                     label ? label : "restore:file", safePath.data(),
                     static_cast<unsigned long long>(size), static_cast<unsigned>(result),
                     static_cast<unsigned>(R_MODULE(result)), static_cast<unsigned>(R_DESCRIPTION(result)),
                     static_cast<unsigned long long>(filesDone), static_cast<unsigned long long>(bytesDone));
        std::fclose(file);
    } catch (...) {}
}
void logSaveSpace(const char* label, FsFileSystem* fs, const char* path) noexcept {
    if (!fs) return;
    s64 freeBytes = -1, totalBytes = -1;
    const Result freeRc = fsFsGetFreeSpace(fs, path, &freeBytes);
    const Result totalRc = fsFsGetTotalSpace(fs, path, &totalBytes);
    try {
        std::lock_guard<std::mutex> lock(g_debugLogMutex);
        std::error_code ec;
        std::filesystem::create_directories("sdmc:/config/CardsNX", ec);
        if (ec) return;
        FILE* file = std::fopen(kDebugLogPath, "ab");
        if (!file) return;
        std::fprintf(file, "%s:free_rc=0x%08X:free_bytes=%lld:total_rc=0x%08X:total_bytes=%lld\n",
                     label ? label : "restore:save-space", static_cast<unsigned>(freeRc),
                     static_cast<long long>(freeBytes), static_cast<unsigned>(totalRc),
                     static_cast<long long>(totalBytes));
        std::fclose(file);
    } catch (...) {}
}

struct HttpReply { long status = 0; CURLcode curl = CURLE_FAILED_INIT; std::string body; };
size_t appendData(char* data, size_t size, size_t count, void* opaque) {
    const size_t n = size * count;
    static_cast<std::string*>(opaque)->append(data, n);
    return n;
}
std::string encode(CURL* curl, const std::string& value) {
    char* escaped = curl_easy_escape(curl, value.c_str(), static_cast<int>(value.size()));
    if (!escaped) return {};
    std::string result(escaped);
    curl_free(escaped);
    return result;
}
HttpReply request(const std::string& url, const std::string& method, const std::string& token,
                  const std::string& body = {}, const std::string& contentType = "application/json",
                  std::atomic<bool>* cancelRequested = nullptr) {
    HttpReply out;
    CURL* curl = curl_easy_init();
    if (!curl) return out;
    curl_slist* headers = nullptr;
    if (!token.empty()) headers = curl_slist_append(headers, ("Authorization: Token token=" + token).c_str());
    if (!contentType.empty()) headers = curl_slist_append(headers, ("Content-Type: " + contentType).c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, appendData);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out.body);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    // Small JSON requests (auth, mount lookup, listing) must not leave the
    // profile screen locked behind a five-minute status query.
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    if (cancelRequested) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, +[](void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return static_cast<std::atomic<bool>*>(opaque)->load(std::memory_order_relaxed) ? 1 : 0;
        });
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancelRequested);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    if (method == "POST" || method == "PUT") {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    }
    out.curl = switchu::tls::perform(curl, url, std::string(kAssets) + "certs/", [&out]() { out.body.clear(); });
    if (out.curl == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out.status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return out;
}
Outcome failure(const std::string& action, const HttpReply& reply) {
    if (reply.curl != CURLE_OK) return {false, reply.status, action + ": TLS/HTTP connection failed (curl " + std::to_string(reply.curl) + ")"};
    return {false, reply.status, action + ": Koofr returned HTTP " + std::to_string(reply.status)};
}
Outcome authorize(const Credentials& credentials, std::string& token, std::atomic<bool>* cancelRequested = nullptr) {
    if (!credentials.configured()) return {false, 0, "Configure your email and application password in Settings > Storage > Koofr."};
    const Json payload{{"email", credentials.email}, {"password", credentials.appPassword}};
    HttpReply reply = request(std::string(kEndpoint) + "/token", "POST", {}, payload.dump(), "application/json", cancelRequested);
    if (reply.curl != CURLE_OK || reply.status != 200) return failure("Autenticación", reply);
    try { token = Json::parse(reply.body).at("token").get<std::string>(); }
    catch (...) { return {false, reply.status, "Koofr returned an invalid token."}; }
    if (token.empty()) return {false, reply.status, "Koofr returned an empty token."};
    return {true, reply.status, "Connection successful."};
}
Outcome primaryMount(const std::string& token, std::string& mount, std::atomic<bool>* cancelRequested = nullptr) {
    HttpReply reply = request(std::string(kEndpoint) + "/api/v2/mounts", "GET", token, {}, {}, cancelRequested);
    if (reply.curl != CURLE_OK || reply.status != 200) return failure("List storage locations", reply);
    try {
        const Json root = Json::parse(reply.body);
        const Json* mounts = nullptr;
        if (root.is_array()) mounts = &root;
        else if (root.is_object() && root.contains("mounts") && root["mounts"].is_array()) mounts = &root["mounts"];
        if (!mounts) return {false, reply.status, "Koofr returned a storage list in an unexpected format."};
        std::vector<std::pair<std::string, bool>> candidates;
        std::vector<std::string> writable;
        for (const auto& item : *mounts) {
            if (!item.is_object()) continue;
            std::string id = item.value("id", item.value("mountId", std::string()));
            if (id.empty()) continue;
            bool primary = false;
            try {
                if (item.contains("isPrimary") && item["isPrimary"].is_boolean()) primary = item["isPrimary"].get<bool>();
                else if (item.contains("is_primary") && item["is_primary"].is_boolean()) primary = item["is_primary"].get<bool>();
            } catch (...) {}
            candidates.emplace_back(id, primary);
            bool canWrite = item.value("canWrite", false) || item.value("canUpload", false);
            try { if (item.contains("permissions") && item["permissions"].is_object()) canWrite |= item["permissions"].value("WRITE", false); }
            catch (...) {}
            if (canWrite) writable.push_back(id);
        }
        for (const auto& candidate : candidates)
            if (candidate.second) { mount = candidate.first; return {true, 200, {}}; }
        // Some compatible Koofr storage endpoints omit isPrimary. A single
        // mount is unambiguous; with several mounts, accept only one writable one.
        if (candidates.size() == 1) { mount = candidates.front().first; return {true, 200, {}}; }
        if (writable.size() == 1) { mount = writable.front(); return {true, 200, {}}; }
        if (candidates.empty()) return {false, reply.status, "Koofr returned no available storage."};
        return {false, reply.status, "Koofr returned " + std::to_string(candidates.size()) + " storage locations, but none is marked as primary. Check the account or server."};
    } catch (...) { return {false, reply.status, "Invalid storage response."}; }
}
std::string hexId(std::uint64_t id) {
    char out[17]; std::snprintf(out, sizeof(out), "%016llX", static_cast<unsigned long long>(id)); return out;
}
std::string uidText(AccountUidLike uid) { return hexId(uid.uid[0]) + hexId(uid.uid[1]); }
std::string normalizeHex(std::string value) {
    if (value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X')) value.erase(0, 2);
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    const auto first = value.find_first_not_of('0');
    return first == std::string::npos ? "0" : value.substr(first);
}
std::string remoteDir(std::uint64_t title, AccountUidLike uid) { return "/SYNC/" + hexId(title) + "/" + uidText(uid); }
std::string dateName() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{}; localtime_r(&now, &tm);
    char out[32]; std::strftime(out, sizeof(out), "%Y-%m-%d_%H-%M-%S", &tm); return out;
}
Outcome ensureDirectory(const std::string& token, const std::string& mount, const std::string& path, std::atomic<bool>* cancelRequested = nullptr) {
    const auto slash = path.find_last_of('/');
    const std::string parent = slash == 0 ? "/" : path.substr(0, slash);
    const std::string name = path.substr(slash + 1);
    CURL* c = curl_easy_init(); if (!c) return {false, 0, "Could not initialize HTTP."};
    const std::string url = std::string(kEndpoint) + "/api/v2/mounts/" + encode(c, mount) + "/files/folder?path=" + encode(c, parent);
    curl_easy_cleanup(c);
    const std::string body = Json{{"name", name}}.dump();
    HttpReply reply = request(url, "POST", token, body, "application/json", cancelRequested);
    if (reply.curl == CURLE_OK && (reply.status == 200 || reply.status == 201 || reply.status == 400 || reply.status == 409))
        return {true, reply.status, {}};
    return failure("Create SYNC folder", reply);
}
Outcome makeRemotePath(const std::string& token, const std::string& mount, const std::string& path, std::atomic<bool>* cancelRequested = nullptr) {
    Outcome r = ensureDirectory(token, mount, "/SYNC", cancelRequested); if (!r.ok) return r;
    const auto first = path.find('/', 1), second = path.find('/', first + 1);
    if (first == std::string::npos || second == std::string::npos) return {false, 0, "Invalid SYNC path."};
    r = ensureDirectory(token, mount, path.substr(0, second), cancelRequested); if (!r.ok) return r;
    return ensureDirectory(token, mount, path, cancelRequested);
}
bool zipDirectory(const std::string& root, const std::string& archive, Json manifest, Progress& progress) {
    zipFile z = zipOpen64(archive.c_str(), APPEND_STATUS_CREATE);
    if (!z) return false;
    bool ok = true;
    std::uint64_t total = 0, done = 0;
    std::vector<std::filesystem::path> paths;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
        if (ec) { ok = false; break; }
        if (it->is_regular_file(ec) && !ec) {
            if (it->path().lexically_relative(root).generic_string() != "manifest.json") paths.push_back(it->path());
        }
        if (ec) { ok = false; break; }
    }
    if (ec) ok = false;
    std::sort(paths.begin(), paths.end(), [&root](const auto& left, const auto& right) {
        return left.lexically_relative(root).generic_string() < right.lexically_relative(root).generic_string();
    });
    for (const auto& path : paths) {
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || total > UINT64_MAX - size) { ok = false; break; }
        total += size;
    }
    Json archivedFiles = Json::array();
    // This runs on the menu worker's small stack. Keeping a 64 KiB local array
    // exhausted that stack while minizip opened the archive (2168-0002).
    std::vector<char> buf(64 * 1024);
    for (const auto& path : paths) {
        if (!ok) break;
        const std::string relative = path.lexically_relative(root).generic_string();
        const std::uint64_t fileSize = std::filesystem::file_size(path, ec);
        if (ec) { ok = false; break; }
        archivedFiles.push_back({{"path", relative}, {"size", fileSize}});
        if (zipOpenNewFileInZip64(z, relative.c_str(), nullptr, nullptr, 0, nullptr, 0, nullptr,
                                 Z_DEFLATED, Z_DEFAULT_COMPRESSION, 1) != ZIP_OK) { ok = false; break; }
        std::ifstream in(path, std::ios::binary);
        if (!in) { zipCloseFileInZip(z); ok = false; break; }
        std::uint64_t readBytes = 0;
        while (in) {
            in.read(buf.data(), buf.size()); const auto n = in.gcount();
            if (n > 0) {
                readBytes += static_cast<std::uint64_t>(n);
                if (zipWriteInFileInZip(z, buf.data(), static_cast<unsigned>(n)) != ZIP_OK) { ok = false; break; }
            }
            done += static_cast<std::uint64_t>(std::max<std::streamsize>(n, 0));
            progress.store(total ? static_cast<unsigned>(std::min<std::uint64_t>(70, done * 70 / total)) : 70);
        }
        if (in.bad() || readBytes != fileSize) ok = false;
        if (zipCloseFileInZip(z) != ZIP_OK) ok = false;
        if (!ok) break;
    }
    if (ok) manifest["files"] = std::move(archivedFiles);
    if (ok && zipOpenNewFileInZip(z, "manifest.json", nullptr, nullptr, 0, nullptr, 0, nullptr,
                                  Z_DEFLATED, Z_DEFAULT_COMPRESSION) == ZIP_OK) {
        const std::string text = manifest.dump(2);
        ok = zipWriteInFileInZip(z, text.data(), static_cast<unsigned>(text.size())) == ZIP_OK;
        ok = zipCloseFileInZip(z) == ZIP_OK && ok;
    } else ok = false;
    return zipClose(z, nullptr) == ZIP_OK && ok;
}
bool safeRelative(const std::string& p) {
    if (p.empty() || p[0] == '/' || p[0] == '\\' || p.find(':') != std::string::npos || p.find('\\') != std::string::npos) return false;
    for (const auto& part : std::filesystem::path(p)) if (part == ".." || part == ".") return false;
    return true;
}
bool extractValidated(const std::string& archive, const std::string& staging, std::uint64_t title,
                      AccountUidLike uid, std::string* validationError = nullptr) {
    auto reject = [validationError, &staging](const char* message) {
        if (validationError) *validationError = message;
        std::error_code cleanupError;
        std::filesystem::remove_all(staging, cleanupError);
        return false;
    };
    unzFile z = unzOpen64(archive.c_str()); if (!z) return false;
    Json manifest;
    std::error_code ec;
    std::filesystem::remove_all(staging, ec); ec.clear(); std::filesystem::create_directories(staging, ec);
    if (ec) { unzClose(z); return false; }
    std::uint64_t total = 0;
    bool ok = unzGoToFirstFile(z) == UNZ_OK;
    while (ok) {
        unz_file_info64 info{}; char name[1024]{};
        if (unzGetCurrentFileInfo64(z, &info, name, sizeof(name), nullptr, 0, nullptr, 0) != UNZ_OK || info.size_filename >= sizeof(name)) { ok = false; break; }
        const std::string rel(name);
        if (!safeRelative(rel) || rel.back() == '/' || info.uncompressed_size > (2ull << 30)
            || info.uncompressed_size > 0xFFFFFFFFu || total > (4ull << 30) - info.uncompressed_size) { ok = false; break; }
        total += info.uncompressed_size;
        if (unzOpenCurrentFile(z) != UNZ_OK) { ok = false; break; }
        const bool isManifest = rel == "manifest.json";
        if (isManifest && info.uncompressed_size > (1u << 20)) ok = false;
        const auto outputPath = std::filesystem::path(staging) / std::filesystem::path(rel);
        if (!isManifest && ok) { std::filesystem::create_directories(outputPath.parent_path(), ec); if (ec) ok = false; }
        std::ofstream output;
        std::string manifestText;
        if (!isManifest && ok) { output.open(outputPath, std::ios::binary | std::ios::trunc); if (!output) ok = false; }
        // Archive extraction also runs on the worker thread; keep bulk I/O
        // storage off its limited stack.
        std::vector<char> buffer(64 * 1024);
        std::uint64_t remaining = info.uncompressed_size;
        while (ok && remaining) {
            const unsigned want = static_cast<unsigned>(std::min<std::uint64_t>(buffer.size(), remaining));
            const int got = unzReadCurrentFile(z, buffer.data(), want);
            if (got <= 0) { ok = false; break; }
            if (isManifest) manifestText.append(buffer.data(), static_cast<std::size_t>(got));
            else output.write(buffer.data(), got);
            if (!isManifest && !output) { ok = false; break; }
            remaining -= static_cast<std::uint64_t>(got);
        }
        if (output.is_open()) output.close();
        if (unzCloseCurrentFile(z) != UNZ_OK) ok = false;
        if (!ok) break;
        if (isManifest) { try { manifest = Json::parse(manifestText); } catch (...) { ok = false; } }
        if (!ok) break;
        if (unzGoToNextFile(z) == UNZ_END_OF_LIST_OF_FILE) break;
    }
    unzClose(z);
    bool valid = false;
    try {
        if (!ok) return reject("The ZIP archive is damaged or incomplete.");
        if (!manifest.is_object() || manifest.value("format", std::string()) != "CardsNX-Koofr-Save-v1")
            return reject("This ZIP does not contain a supported CardsNX save manifest.");
        std::string manifestTitle;
        if (manifest.contains("titleId")) {
            const auto& id = manifest["titleId"];
            if (id.is_string()) manifestTitle = id.get<std::string>();
            else if (id.is_number_unsigned()) manifestTitle = hexId(id.get<std::uint64_t>());
            else if (id.is_number_integer()) manifestTitle = hexId(static_cast<std::uint64_t>(id.get<std::int64_t>()));
        }
        if (normalizeHex(manifestTitle) != normalizeHex(hexId(title)))
            return reject("This backup belongs to a different game.");
        if (!manifest.contains("uid") || !manifest["uid"].is_string()
            || normalizeHex(manifest["uid"].get<std::string>()) != normalizeHex(uidText(uid)))
            return reject("This backup belongs to a different console profile.");
        valid = true;
    }
    catch (...) { valid = false; }
    // The archive's CRCs are checked while extracting. Save hashes and the
    // manifest's optional file list are informational and do not block restore.
    if (!valid && validationError && validationError->empty()) *validationError = "The ZIP archive failed validation.";
    if (!valid) std::filesystem::remove_all(staging, ec);
    return valid;
}
bool downloadFile(const std::string& token, const std::string& mount, const std::string& remote,
                  const std::string& local, Progress& progress, std::atomic<bool>* cancelRequested = nullptr) {
    CURL* c = curl_easy_init(); if (!c) return false;
    char* encodedPath = curl_easy_escape(c, remote.c_str(), static_cast<int>(remote.size()));
    const std::string url = std::string(kEndpoint) + "/content/api/v2/mounts/" + mount + "/files/get?path=" + (encodedPath ? encodedPath : "");
    if (encodedPath) curl_free(encodedPath);
    FILE* f = std::fopen(local.c_str(), "wb"); if (!f) { curl_easy_cleanup(c); return false; }
    struct Sink { FILE* file; } sink{f};
    curl_slist* headers = curl_slist_append(nullptr, ("Authorization: Token token=" + token).c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str()); curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](char* data, size_t size, size_t count, void* opaque) -> size_t {
        auto* dst = static_cast<Sink*>(opaque);
        return dst->file ? std::fwrite(data, size, count, dst->file) * size : 0;
    });
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink); curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L); curl_easy_setopt(c, CURLOPT_TIMEOUT, 300L);
    struct TransferControl { Progress* progress; std::atomic<bool>* cancel; } control{&progress, cancelRequested};
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, +[](void* opaque, curl_off_t total, curl_off_t now, curl_off_t, curl_off_t) -> int {
        auto* ctl = static_cast<TransferControl*>(opaque);
        if (ctl->cancel && ctl->cancel->load(std::memory_order_relaxed)) return 1;
        if (total > 0) ctl->progress->store(20u + static_cast<unsigned>(std::min<curl_off_t>(60, now * 60 / total)));
        return 0;
    });
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &control); curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    const CURLcode rc = switchu::tls::perform(c, url, std::string(kAssets) + "certs/", [&sink, &local]() {
        if (sink.file) std::fclose(sink.file);
        sink.file = std::fopen(local.c_str(), "wb");
    });
    long status = 0; curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (sink.file) std::fclose(sink.file); curl_slist_free_all(headers); curl_easy_cleanup(c);
    return rc == CURLE_OK && status == 200;
}
bool uploadFile(const std::string& token, const std::string& mount, const std::string& remoteDir,
                const std::string& filename, const std::string& local, Progress& progress,
                std::atomic<bool>* cancelRequested = nullptr) {
    CURL* c = curl_easy_init(); if (!c) return false;
    const std::string path = remoteDir;
    const std::string url = std::string(kEndpoint) + "/content/api/v2/mounts/" + encode(c, mount) + "/files/put?path=" + encode(c, path) + "&filename=" + encode(c, filename) + "&info=true&autorename=false&overwrite=false";
    curl_mime* mime = curl_mime_init(c); curl_mimepart* part = curl_mime_addpart(mime);
    curl_mime_name(part, "file"); curl_mime_filedata(part, local.c_str());
    curl_slist* headers = curl_slist_append(nullptr, ("Authorization: Token token=" + token).c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str()); curl_easy_setopt(c, CURLOPT_MIMEPOST, mime); curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L); curl_easy_setopt(c, CURLOPT_TIMEOUT, 300L);
    struct TransferControl { Progress* progress; std::atomic<bool>* cancel; } control{&progress, cancelRequested};
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, +[](void* opaque, curl_off_t total, curl_off_t now, curl_off_t, curl_off_t) -> int {
        auto* ctl = static_cast<TransferControl*>(opaque);
        if (ctl->cancel && ctl->cancel->load(std::memory_order_relaxed)) return 1;
        if (total > 0) ctl->progress->store(70u + static_cast<unsigned>(std::min<curl_off_t>(29, now * 29 / total)));
        return 0;
    });
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &control); curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    const CURLcode rc = switchu::tls::perform(c, url, std::string(kAssets) + "certs/");
    long status = 0; curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers); curl_mime_free(mime); curl_easy_cleanup(c);
    return rc == CURLE_OK && status >= 200 && status < 300;
}
std::string mountName(std::uint64_t title) { return "knx" + hexId(title); }
bool mountSave(std::uint64_t title, AccountUidLike user, std::string& device, std::string& error) {
    device = mountName(title);
    AccountUid uid{}; uid.uid[0] = user.uid[0]; uid.uid[1] = user.uid[1];
    const Result rc = fsdevMountSaveData(device.c_str(), title, uid);
    if (R_FAILED(rc)) { error = "Could not mount the save (0x"; char b[16]; std::snprintf(b, sizeof(b), "%08X", rc); error += b; error += "). Close the game and try again."; return false; }
    return true;
}
struct SaveMountGuard {
    const std::string& device;
    bool mounted = true;
    ~SaveMountGuard() { if (mounted) fsdevUnmountDevice(device.c_str()); }
    Result close() {
        if (!mounted) return 0;
        mounted = false;
        return fsdevUnmountDevice(device.c_str());
    }
};
bool saveToArchive(const std::string& device, std::uint64_t title, AccountUidLike uid,
                   const std::string& game, const std::string& profile, const std::string& archive,
                   Progress& progress) {
    const std::string root = device + ":/";
    Json files = Json::array();
    std::error_code ec;
    for (const auto& e : std::filesystem::recursive_directory_iterator(root, ec)) {
        if (ec) return false;
        if (e.is_regular_file()) files.push_back({{"path", e.path().lexically_relative(root).generic_string()}, {"size", e.file_size()}});
    }
    const Json manifest{{"format", "CardsNX-Koofr-Save-v1"}, {"titleId", hexId(title)}, {"uid", uidText(uid)},
                        {"game", game}, {"profile", profile}, {"created", dateName()},
                        {"files", files}};
    return zipDirectory(root, archive, manifest, progress);
}
bool applyDirectory(const std::string& source, const std::string& device, std::string& error) {
    const std::string root = device + ":/";
    std::error_code ec;

    FsFileSystem* saveFs = nullptr;
    char saveRoot[FS_MAX_PATH]{};
    if (fsdevTranslatePath(root.c_str(), &saveFs, saveRoot) != 0 || !saveFs) {
        const Result rc = fsdevGetLastResult();
        logResult("restore:translate-save-root", rc);
        char code[16]{};
        std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(rc));
        error = "Could not resolve the save root (" + std::string(code) + ").";
        return false;
    }

    std::uint64_t requiredFiles = 0;
    std::uint64_t requiredBytes = 0;
    std::filesystem::recursive_directory_iterator scan(source, ec), scanEnd;
    if (ec) {
        error = "Could not inspect the prepared backup before restore: " + ec.message();
        logStage("restore:preflight-enumeration-failed");
        return false;
    }
    for (; scan != scanEnd; scan.increment(ec)) {
        if (ec) {
            error = "Could not inspect the prepared backup before restore: " + ec.message();
            logStage("restore:preflight-enumeration-failed");
            return false;
        }
        const bool regular = scan->is_regular_file(ec);
        if (ec) {
            error = "Could not inspect a prepared backup file: " + ec.message();
            logStage("restore:preflight-file-inspection-failed");
            return false;
        }
        if (!regular) continue;
        const std::uintmax_t size = scan->file_size(ec);
        if (ec || size > std::numeric_limits<std::uint64_t>::max() - requiredBytes) {
            error = "Could not calculate the prepared backup size.";
            logStage("restore:preflight-size-failed");
            return false;
        }
        ++requiredFiles;
        requiredBytes += static_cast<std::uint64_t>(size);
    }
    logCount("restore:preflight-files", static_cast<std::size_t>(requiredFiles));
    logCount("restore:preflight-required-bytes", static_cast<std::size_t>(requiredBytes));
    s64 totalSpace = -1;
    const Result totalSpaceRc = fsFsGetTotalSpace(saveFs, saveRoot, &totalSpace);
    logResult("restore:preflight-total-space", totalSpaceRc);
    if (R_SUCCEEDED(totalSpaceRc) && totalSpace >= 0 && requiredBytes > static_cast<std::uint64_t>(totalSpace)) {
        logStage("restore:preflight-capacity-failed");
        error = "This backup needs " + std::to_string(requiredBytes)
              + " bytes, but the selected save supports " + std::to_string(totalSpace)
              + " bytes. The existing save was not changed.";
        return false;
    }
    logSaveSpace("restore:preflight-space", saveFs, saveRoot);
    logSaveSpace("restore:save-space-before-clean", saveFs, saveRoot);
    const Result cleanRc = fsFsCleanDirectoryRecursively(saveFs, saveRoot);
    logResult("restore:clean-save", cleanRc);
    if (R_FAILED(cleanRc)) {
        char code[16]{};
        std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(cleanRc));
        error = "The system could not clear the save (" + std::string(code) + ").";
        return false;
    }
    const Result cleanCommitRc = fsFsCommit(saveFs);
    logResult("restore:commit-clean-save", cleanCommitRc);
    if (R_FAILED(cleanCommitRc)) {
        char code[16]{};
        std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(cleanCommitRc));
        error = "The system could not commit the cleared save (" + std::string(code) + ").";
        return false;
    }
    logSaveSpace("restore:save-space-after-clean", saveFs, saveRoot);

    std::vector<u8> buffer(128 * 1024);
    std::uint64_t filesDone = 0;
    std::uint64_t bytesDone = 0;
    std::filesystem::recursive_directory_iterator it(source, ec), sourceEnd;
    if (ec) { error = "Could not read the prepared backup: " + ec.message(); return false; }
    for (; it != sourceEnd; it.increment(ec)) {
        if (ec) { error = "Could not enumerate the prepared backup: " + ec.message(); return false; }
        const auto src = it->path();
        const auto rel = src.lexically_relative(source);
        if (rel.empty() || rel.is_absolute() || !safeRelative(rel.generic_string())) {
            error = "The backup contains an invalid path.";
            return false;
        }
        const std::string devicePath = root + rel.generic_string();
        FsFileSystem* pathFs = nullptr;
        char savePath[FS_MAX_PATH]{};
        if (fsdevTranslatePath(devicePath.c_str(), &pathFs, savePath) != 0 || pathFs != saveFs) {
            const Result pathRc = fsdevGetLastResult();
            logResult("restore:translate-entry", pathRc);
            char code[16]{};
            std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(pathRc));
            error = "Could not resolve a save file path (" + std::string(code) + ").";
            return false;
        }
        const bool directory = it->is_directory(ec);
        if (ec) { error = "Could not inspect the prepared backup: " + ec.message(); return false; }
        if (directory) {
            const Result rc = fsFsCreateDirectory(pathFs, savePath);
            logResult("restore:create-directory", rc);
            logRestoreFile("restore:create-directory-detail", rel.generic_string(), 0, rc, filesDone, bytesDone);
            if (R_FAILED(rc)) {
                char code[16]{};
                std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(rc));
                error = "Could not create a save folder (" + std::string(code) + ").";
                return false;
            }
            continue;
        }
        const bool regular = it->is_regular_file(ec);
        if (ec || !regular) { error = "The backup contains an unsupported entry."; return false; }
        const auto fileSize = std::filesystem::file_size(src, ec);
        if (ec || fileSize > static_cast<std::uintmax_t>(INT64_MAX)) {
            error = "Could not read a backup file size.";
            return false;
        }
        std::ifstream input(src, std::ios::binary);
        if (!input) { error = "Could not open a file from the prepared backup."; return false; }

        Result rc = fsFsCreateFile(pathFs, savePath, static_cast<s64>(fileSize), 0);
        logResult("restore:create-file", rc);
        logRestoreFile("restore:create-file-detail", rel.generic_string(), static_cast<std::uint64_t>(fileSize),
                       rc, filesDone, bytesDone);
        if (R_FAILED(rc)) {
            logSaveSpace("restore:save-space-create-file-failed", saveFs, saveRoot);
            char code[16]{};
            std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(rc));
            if (R_MODULE(rc) == 2 && R_DESCRIPTION(rc) >= 30 && R_DESCRIPTION(rc) <= 45) {
                error = "The selected save ran out of space while creating '" + rel.generic_string() + "' ("
                      + std::to_string(fileSize) + " bytes requested after " + std::to_string(filesDone)
                      + " files / " + std::to_string(bytesDone) + " bytes restored; " + code + ").";
            } else {
                error = "Could not create save file '" + rel.generic_string() + "' (" + std::string(code)
                      + ", module " + std::to_string(R_MODULE(rc)) + ", description "
                      + std::to_string(R_DESCRIPTION(rc)) + ", " + std::to_string(fileSize) + " bytes).";
            }
            return false;
        }
        FsFile output{};
        rc = fsFsOpenFile(pathFs, savePath, FsOpenMode_Write, &output);
        logResult("restore:open-file", rc);
        logRestoreFile("restore:open-file-detail", rel.generic_string(), static_cast<std::uint64_t>(fileSize),
                       rc, filesDone, bytesDone);
        if (R_FAILED(rc)) {
            char code[16]{};
            std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(rc));
            error = "Could not open a save file (" + std::string(code) + ").";
            return false;
        }

        s64 offset = 0;
        bool writeOk = true;
        while (input) {
            input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize got = input.gcount();
            if (got <= 0) break;
            rc = fsFileWrite(&output, offset, buffer.data(), static_cast<u64>(got), FsWriteOption_None);
            if (R_FAILED(rc)) { writeOk = false; break; }
            offset += got;
        }
        if (writeOk && input.bad()) {
            writeOk = false;
            error = "Failed to read a file from the prepared backup.";
            logStage("restore:source-read-failed");
        }
        if (writeOk && offset != static_cast<s64>(fileSize)) {
            writeOk = false;
            error = "A backup file was read incompletely.";
            logStage("restore:source-short-read");
        }
        if (writeOk) {
            rc = fsFileFlush(&output);
            logResult("restore:flush-file", rc);
            logRestoreFile("restore:flush-file-detail", rel.generic_string(), static_cast<std::uint64_t>(fileSize),
                           rc, filesDone, bytesDone);
            if (R_FAILED(rc)) writeOk = false;
        }
        fsFileClose(&output);
        if (!writeOk) {
            if (error.empty()) {
                logResult("restore:write-file", rc);
                char code[16]{};
                std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(rc));
                error = "Failed to write a save file (" + std::string(code) + ").";
            }
            logRestoreFile("restore:write-file-detail", rel.generic_string(), static_cast<std::uint64_t>(fileSize),
                           rc, filesDone, bytesDone);
            return false;
        }
        // libnx requires a savedata commit after each file-close.
        rc = fsFsCommit(saveFs);
        logResult("restore:commit-file", rc);
        logRestoreFile("restore:commit-file-detail", rel.generic_string(), static_cast<std::uint64_t>(fileSize),
                       rc, filesDone, bytesDone);
        if (R_FAILED(rc)) {
            char code[16]{};
            std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(rc));
            error = "Could not commit a save file (" + std::string(code) + ").";
            return false;
        }
        ++filesDone;
        bytesDone += static_cast<std::uint64_t>(fileSize);
    }
    if (ec) { error = "Failed to read the prepared backup: " + ec.message(); return false; }
    return true;
}
} // namespace

Credentials loadCredentials() {
    try { std::ifstream in(kCredentialsPath); if (!in) return {}; const Json j = Json::parse(in); return {j.value("email", std::string()), j.value("appPassword", std::string())}; }
    catch (...) { return {}; }
}
bool saveCredentials(const Credentials& credentials, std::string& error) {
    if (credentials.email.empty() && credentials.appPassword.empty()) { error = "Enter at least one Koofr account detail."; return false; }
    std::error_code ec; std::filesystem::create_directories("sdmc:/config/CardsNX", ec);
    if (ec) { error = "Could not create config/CardsNX."; return false; }
    const std::string temp = std::string(kCredentialsPath) + ".tmp";
    const std::string previous = std::string(kCredentialsPath) + ".previous";
    { std::ofstream out(temp, std::ios::binary | std::ios::trunc); out << Json{{"email", credentials.email}, {"appPassword", credentials.appPassword}}.dump(2) << '\n'; if (!out) { error = "Could not write koofr.json."; return false; } }
    // libnx's SD filesystem may reject rename(temp, target) when target exists.
    // Move the old file aside first and restore it if installing the new file fails.
    std::filesystem::remove(previous, ec);
    if (ec) { std::filesystem::remove(temp); error = "Could not remove koofr.json.previous."; return false; }
    ec.clear();
    const bool hadOld = std::filesystem::exists(kCredentialsPath, ec) && !ec;
    ec.clear();
    if (hadOld) {
        std::filesystem::rename(kCredentialsPath, previous, ec);
        if (ec) { std::filesystem::remove(temp); error = "Could not move koofr.json aside for replacement."; return false; }
    }
    std::filesystem::rename(temp, kCredentialsPath, ec);
    if (ec) {
        std::error_code restoreError;
        if (hadOld) std::filesystem::rename(previous, kCredentialsPath, restoreError);
        std::filesystem::remove(temp);
        error = restoreError ? "Could not save koofr.json or restore the previous file." : "Could not save koofr.json; the previous file was preserved.";
        return false;
    }
    if (hadOld) std::filesystem::remove(previous, ec);
    return true;
}
Outcome testConnection(std::atomic<bool>* cancelRequested) {
    logStage("test:begin");
    std::string token, mount; Outcome result = authorize(loadCredentials(), token, cancelRequested); if (!result.ok) return result;
    logStage("test:authenticated");
    result = primaryMount(token, mount, cancelRequested); if (!result.ok) return result;
    logStage("test:primary-mount-found");
    logStage("test:done");
    return {true, 200, "Connected to the primary storage."};
}
Outcome listBackups(std::uint64_t title, AccountUidLike uid, std::vector<BackupFile>& out, std::atomic<bool>* cancelRequested) {
    logStage("list:begin");
    out.clear(); std::string token, mount; Outcome r = authorize(loadCredentials(), token, cancelRequested); if (!r.ok) return r;
    r = primaryMount(token, mount, cancelRequested); if (!r.ok) return r;
    logStage("list:mount-ready");
    CURL* c = curl_easy_init(); if (!c) return {false, 0, "Could not initialize HTTP."};
    const std::string url = std::string(kEndpoint) + "/api/v2/mounts/" + encode(c, mount) + "/files/list?path=" + encode(c, remoteDir(title, uid));
    curl_easy_cleanup(c);
    auto fetchList = [&]() -> Outcome {
        out.clear();
        HttpReply reply = request(url, "GET", token, {}, {}, cancelRequested);
        if (reply.curl != CURLE_OK) return failure("List backups", reply);
        // A newly created Koofr folder can briefly answer 404 before its
        // listing endpoint catches up. Treat that as an empty result so the
        // short retry loop below can cover the propagation delay.
        if (reply.status == 404) { logCount("list:items", 0); logCount("list:zip-backups", 0); return {true, reply.status, {}}; }
        if (reply.status != 200) return failure("List backups", reply);
        try {
            const Json root = Json::parse(reply.body);
            const Json* files = root.is_array() ? &root : (root.is_object() && root.contains("files") && root["files"].is_array() ? &root["files"] : nullptr);
            if (!files) return {false, reply.status, "Koofr returned an invalid backup list."};
            logCount("list:items", files->size());
            for (const auto& f : *files) {
                if (!f.is_object()) continue;
                const std::string n = f.value("name", std::string());
                std::string lower = n;
                std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                std::string type;
                if (f.contains("type") && f["type"].is_string()) type = f["type"].get<std::string>();
                std::transform(type.begin(), type.end(), type.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".zip") == 0 && type != "dir") {
                    std::int64_t modified = 0;
                    std::uint64_t size = 0;
                    if (f.contains("modified") && f["modified"].is_number()) modified = f["modified"].get<std::int64_t>();
                    if (f.contains("size") && f["size"].is_number_unsigned()) size = f["size"].get<std::uint64_t>();
                    else if (f.contains("size") && f["size"].is_number_integer()) size = static_cast<std::uint64_t>(std::max<std::int64_t>(0, f["size"].get<std::int64_t>()));
                    out.push_back({n, modified, size});
                }
            }
            logCount("list:zip-backups", out.size());
            return {true, reply.status, {}};
        } catch (...) { return {false, reply.status, "Koofr returned an invalid backup list."}; }
    };
    r = fetchList();
    // Koofr can acknowledge a new upload before its listing view catches up.
    for (int retry = 0; r.ok && out.empty() && retry < 2; ++retry) {
        logStage("list:empty-retry");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        r = fetchList();
    }
    if (!r.ok) return r;
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.modified > b.modified; });
    logStage(out.empty() ? "list:no-zip-backups" : "list:done");
    return {true, 200, out.empty() ? "No ZIP backups found for this game and profile." : "Backups loaded successfully."};
}
Outcome uploadSave(std::uint64_t title, AccountUidLike uid, const std::string& game,
                   const std::string& profile, Progress& progress,
                   std::atomic<bool>* cancelRequested, std::atomic<bool>* canCancel) {
    logStage("upload:begin");
    progress.store(1);
    std::string device, error;
    logStage("upload:mount-save");
    if (!mountSave(title, uid, device, error)) return {false, 0, error};
    SaveMountGuard mounted{device};
    logStage("upload:save-mounted");
    std::error_code ec;
    std::filesystem::create_directories(kTempRoot, ec);
    const std::string archive = std::string(kTempRoot) + "/upload.zip";
    RemoveFileOnExit removeArchive{archive};
    logStage("upload:archive-create-begin");
    const bool zipped = !ec && saveToArchive(device, title, uid, game, profile, archive, progress);
    logStage(zipped ? "upload:archive-create-ok" : "upload:archive-create-failed");
    const Result unmountRc = mounted.close();
    if (!zipped) { std::filesystem::remove(archive, ec); return {false, 0, "Could not create the save archive."}; }
    if (R_FAILED(unmountRc)) { std::filesystem::remove(archive, ec); return {false, 0, "The save was archived, but could not be unmounted."}; }
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() % 1000;
    const std::string filename = "backup-" + dateName() + "-" + std::to_string(milliseconds) + ".zip";

    std::string token, mount;
    Outcome r = authorize(loadCredentials(), token, cancelRequested); if (!r.ok) return r;
    logStage("upload:authenticated");
    r = primaryMount(token, mount, cancelRequested); if (!r.ok) return r;
    logStage("upload:primary-mount-found");
    const std::string folder = remoteDir(title, uid);
    r = makeRemotePath(token, mount, folder, cancelRequested); if (!r.ok) return r;
    logStage("upload:remote-folder-ready");
    if (!uploadFile(token, mount, folder, filename, archive, progress, cancelRequested)) return {false, 0, "Koofr could not upload the archive."};
    logStage("upload:remote-upload-ok");
    progress.store(100);
    std::filesystem::remove(archive, ec);
    logStage("upload:done");
    return {true, 200, "Backup uploaded successfully: " + filename};
}
Outcome restoreSave(std::uint64_t title, AccountUidLike uid, const BackupFile& backup, Progress& progress,
                    std::atomic<bool>* cancelRequested, std::atomic<bool>* canCancel) {
    logStage("restore:begin");
    if (!safeRelative(backup.name) || backup.name.find('/') != std::string::npos) return {false, 0, "Invalid backup file name."};
    progress.store(1); std::string token, mount; Outcome r = authorize(loadCredentials(), token, cancelRequested); if (!r.ok) return r;
    r = primaryMount(token, mount, cancelRequested); if (!r.ok) return r;
    std::error_code ec; std::filesystem::create_directories(kTempRoot, ec);
    const std::string archive = std::string(kTempRoot) + "/restore.zip";
    RemoveFileOnExit removeArchive{archive};
    const std::string remote = remoteDir(title, uid) + "/" + backup.name;
    logStage("restore:download-begin");
    if (ec || !downloadFile(token, mount, remote, archive, progress, cancelRequested)) return {false, 0, "Could not download the backup."};
    logStage("restore:download-ok");
    const std::string stage = std::string(kTempRoot) + "/restore";
    RemoveDirectoryOnExit removeStage{stage};
    logStage("restore:zip-validation-begin");
    std::string validationError;
    if (!extractValidated(archive, stage, title, uid, &validationError))
        return {false, 0, validationError.empty() ? "The ZIP archive failed validation." : validationError};
    logStage("restore:zip-validation-ok");
    std::string device, error; if (!mountSave(title, uid, device, error)) return {false, 0, error};
    SaveMountGuard mounted{device};
    if (cancelRequested && cancelRequested->load(std::memory_order_relaxed))
        return {false, 0, "Restore canceled; the local save was not changed."};
    if (canCancel) canCancel->store(false, std::memory_order_relaxed);
    logStage("restore:apply-begin");
    std::string applyError;
    const bool applied = applyDirectory(stage, device, applyError);
    Result commitResult = 0;
    if (applied) {
        commitResult = fsdevCommitDevice(device.c_str());
        logResult("restore:commit", commitResult);
    }
    if (!applied || R_FAILED(commitResult)) {
        logStage(applied ? "restore:commit-failed" : "restore:apply-failed");
        const Result unmountRc = mounted.close();
        logResult("restore:failed-unmount", unmountRc);
        if (!applied) return {false, 0, "Restore failed while writing the save: " + applyError};
        char code[16]{};
        std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(commitResult));
        return {false, commitResult, "Restore failed while committing the save (" + std::string(code) + ")."};
    }
    const Result unmountRc = mounted.close();
    logResult("restore:unmount", unmountRc);
    if (R_FAILED(unmountRc)) return {false, 0, "The save was written, but could not be unmounted."};
    progress.store(100); logStage("restore:done"); return {true, 200, "Backup restored successfully."};
}
} // namespace cards::koofr
