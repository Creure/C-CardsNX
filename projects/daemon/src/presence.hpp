#pragma once
// Discord: "Playing <game>" on your profile, with the game's icon and how long, while a game runs.
// CardsNX's Settings > Internet turns it on (sdmc:/config/CardsNX/presence.json). HOME's own Discord
// connection stops during games, so this one lives here, in the daemon, which keeps running: it signs
// in with the HomeNX Discord account when a game starts and signs out when it closes, and Discord then
// takes the status away. It keeps nothing it doesn't need: the first message (megabytes for an
// account in many servers) and anything big are skipped as they arrive. Off unless turned on: setting
// a status from a user account is automating it, which Discord's rules don't allow.
#include <switch.h>

#include <malloc.h>
#include <reent.h>

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <switchu/file_log.hpp>
#include <switchu/tls_roots.hpp>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include <cctype>
#include <sys/stat.h>

namespace switchu::daemon::presence {
namespace detail {

// The Discord application the icons are shown under (Discord Developer Portal; its ID is public).
// Empty: the status shows without an icon. presence.json's "app_id" overrides it.
inline constexpr const char* kAppId = "1575624687994798201"; // ("Nintendo Switch", Adam's)
inline constexpr const char* kUserAgent =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36";
inline constexpr size_t kKeep = 16 * 1024; // messages bigger than this are skipped, never stored

inline Thread g_thread;
inline std::atomic<bool> g_run{false};
inline bool g_started = false;

struct Config {
    bool enabled = false;
    std::string appId, token;
};

inline void plog(const char* fmt, ...) {
    constexpr const char* kPath = "sdmc:/config/CardsNX/presence.log";
    FILE* f = std::fopen(kPath, "a");
    if (!f) return;
    std::fseek(f, 0, SEEK_END);
    if (std::ftell(f) > 64 * 1024) { // (kept small: the newest only)
        std::fclose(f);
        f = std::fopen(kPath, "w");
        if (!f) return;
    }
    std::fprintf(f, "[%lld] ", static_cast<long long>(std::time(nullptr)));
    va_list args;
    va_start(args, fmt);
    std::vfprintf(f, fmt, args);
    va_end(args);
    std::fputc('\n', f);
    std::fclose(f);
}

inline Config readConfig() {
    Config c;
    try {
        std::ifstream f("sdmc:/config/CardsNX/presence.json");
        if (f) {
            const auto j = nlohmann::json::parse(f, nullptr, false);
            if (j.is_object()) {
                c.enabled = j.value("enabled", false);
                c.appId = j.value("app_id", std::string());
            }
        }
        if (c.appId.empty()) c.appId = kAppId;
        std::ifstream d("sdmc:/config/CardsNX/discord.json"); // (the HomeNX Discord sign-in)
        if (d) {
            const auto j = nlohmann::json::parse(d, nullptr, false);
            if (j.is_object() && j.contains("accounts") && j["accounts"].is_array()) {
                const std::string current = j.value("current", std::string());
                for (const auto& a : j["accounts"]) {
                    if (!a.is_object()) continue;
                    const std::string token = a.value("token", std::string());
                    if (!token.empty() && (c.token.empty() || a.value("id", std::string()) == current)) c.token = token;
                }
            }
        }
    } catch (...) {
        c.enabled = false;
    }
    return c;
}

inline std::string jsonText(const std::string& s) {
    std::string out = "\"";
    for (unsigned char ch : s) {
        if (ch == '"' || ch == '\\') {
            out += '\\';
            out += static_cast<char>(ch);
        } else if (ch < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
            out += buf;
        } else {
            out += static_cast<char>(ch);
        }
    }
    return out + "\"";
}

inline std::string base64(const unsigned char* d, size_t n) {
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
        const unsigned v = (d[i] << 16) | ((i + 1 < n ? d[i + 1] : 0) << 8) | (i + 2 < n ? d[i + 2] : 0);
        out += k[(v >> 18) & 63];
        out += k[(v >> 12) & 63];
        out += i + 1 < n ? k[(v >> 6) & 63] : '=';
        out += i + 2 < n ? k[v & 63] : '=';
    }
    return out;
}

// A number after "key": in a small JSON message (no parser needed for op, s, heartbeat_interval).
inline long long numberAfter(const std::string& s, const char* key, long long fallback) {
    const size_t at = s.find(key);
    if (at == std::string::npos) return fallback;
    const char* p = s.c_str() + at + std::strlen(key);
    while (*p == ' ' || *p == ':') ++p;
    if (*p < '0' || *p > '9') return fallback;
    return std::strtoll(p, nullptr, 10);
}

inline size_t keepText(char* data, size_t size, size_t count, void* out) {
    auto* s = static_cast<std::string*>(out);
    if (s->size() < 64 * 1024) s->append(data, std::min(size * count, 64 * 1024 - s->size()));
    return size * count;
}

// One HTTPS request to Discord's API with the account's token. Returns the body ("" if it failed).
// The daemon's malloc/free/new are Atmosphere's allocator on a 2 MB static heap (ecs.cpp) that all
// of HOME's core shares; the process's real heap (8 MB) is newlib's, which only stdio and strdup
// used. curl's buffers in the small shared heap crashed HOME, twice, with curl's own pointers
// overwritten by its request text (2026-11-28, found with symbols: Curl_hash_pick, then
// Curl_checkheaders). Everything here (curl, this thread's stack, a game's control data) takes
// newlib's heap instead: thread-safe, its own, and roomy.
inline void* nlMalloc(size_t n) { return _malloc_r(_REENT, n); }
inline void nlFree(void* p) { _free_r(_REENT, p); }
inline void* nlRealloc(void* p, size_t n) { return _realloc_r(_REENT, p, n); }
inline void* nlCalloc(size_t count, size_t n) { return _calloc_r(_REENT, count, n); }
inline char* nlStrdup(const char* text) {
    const size_t n = std::strlen(text) + 1;
    char* copy = static_cast<char*>(nlMalloc(n));
    if (copy) std::memcpy(copy, text, n);
    return copy;
}

// curl's own account of each step, into presence.log (what it was doing when HOME crashed).
inline int curlSays(CURL*, curl_infotype type, char* data, size_t size, void*) {
    if (type != CURLINFO_TEXT) return 0;
    std::string line(data, std::min<size_t>(size, 160));
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    plog("  curl: %s", line.c_str());
    return 0;
}

inline std::string api(const std::string& token, const std::string& path, const std::string& post = std::string()) {
    plog("api %s: start", path.c_str());
    CURL* c = curl_easy_init();
    if (!c) return {};
    curl_easy_setopt(c, CURLOPT_VERBOSE, 1L);
    curl_easy_setopt(c, CURLOPT_DEBUGFUNCTION, curlSays);
    std::string body;
    const std::string url = "https://discord.com/api/v9" + path;
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("Authorization: " + token).c_str());
    headers = curl_slist_append(headers, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_USERAGENT, kUserAgent);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, keepText);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    if (!post.empty()) curl_easy_setopt(c, CURLOPT_POSTFIELDS, post.c_str());
    plog("api %s: sending", path.c_str());
    const CURLcode rc = switchu::tls::perform(c, url, switchu::tls::kHomeCerts, [&body]() { body.clear(); });
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    plog("api %s: done (curl %d, HTTP %ld, %zu bytes)", path.c_str(), static_cast<int>(rc), status, body.size());
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    return rc == CURLE_OK && status >= 200 && status < 300 ? body : std::string();
}

// The Discord gateway, kept small: a WebSocket over curl that keeps only small messages.
class Gateway {
public:
    ~Gateway() { close(); }
    bool isOpen() const { return m_curl != nullptr; }

    bool open(const std::string& host = "gateway.discord.gg", const std::string& path = "/?v=10&encoding=json") {
        close();
        CURL* c = curl_easy_init();
        if (!c) return false;
        m_curl = c;
        const std::string target = "https://" + host + ":443/";
        curl_easy_setopt(c, CURLOPT_URL, target.c_str());
        curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 12000L);
        curl_easy_setopt(c, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(c, CURLOPT_SSL_ENABLE_ALPN, 0L);
        if (switchu::tls::perform(c, target, switchu::tls::kHomeCerts) != CURLE_OK) {
            close();
            return false;
        }
        unsigned char key[16];
        randomGet(key, sizeof(key));
        const std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\n"
                              + "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                              + "Sec-WebSocket-Key: " + base64(key, sizeof(key)) + "\r\n"
                              + "Origin: https://" + (host == "gateway.discord.gg" ? std::string("discord.com") : host)
                              + "\r\nUser-Agent: " + kUserAgent + "\r\n\r\n";
        if (!sendAll(req.data(), req.size())) return false;
        std::string head;
        const u64 deadline = armGetSystemTick() + armNsToTicks(12'000'000'000ULL);
        char buf[1024];
        while (armGetSystemTick() < deadline) {
            size_t n = 0;
            const CURLcode rc = curl_easy_recv(c, buf, sizeof(buf), &n);
            if (rc == CURLE_OK && n > 0) {
                head.append(buf, n);
                const size_t end = head.find("\r\n\r\n");
                if (end == std::string::npos) {
                    if (head.size() > 16384) break;
                    continue;
                }
                if (head.compare(0, 12, "HTTP/1.1 101") != 0) break;
                feed(head.data() + end + 4, head.size() - end - 4); // (anything after it is already frames)
                return true;
            }
            if (rc != CURLE_AGAIN) break;
            svcSleepThread(5'000'000ULL);
        }
        close();
        return false;
    }

    void close() {
        if (!m_curl) return;
        const unsigned char bye[2] = {0x03, 0xE8}; // 1000: done
        sendFrame(0x8, bye, 2);
        curl_easy_cleanup(m_curl);
        m_curl = nullptr;
        m_have = 0;
        m_left = 0;
        m_skip = false;
        m_message.clear();
        m_ready.clear();
    }

    bool sendText(const std::string& s) { return sendFrame(0x1, reinterpret_cast<const unsigned char*>(s.data()), s.size()); }
    bool sendText(const char* d, size_t n) { return sendFrame(0x1, reinterpret_cast<const unsigned char*>(d), n); }
    bool sendBinary(const void* d, size_t n) { return sendFrame(0x2, static_cast<const unsigned char*>(d), n); }

    // Reads what has arrived. Complete small messages go to `out`; false once the connection is gone.
    bool poll(std::vector<std::string>& out) {
        if (!m_curl) return false;
        char buf[4096];
        for (int i = 0; i < 64; ++i) {
            size_t n = 0;
            const CURLcode rc = curl_easy_recv(m_curl, buf, sizeof(buf), &n);
            if (rc == CURLE_AGAIN) break;
            if (rc != CURLE_OK || n == 0) {
                close();
                return false;
            }
            if (!feed(buf, n)) {
                close();
                return false;
            }
        }
        out.swap(m_ready);
        m_ready.clear();
        return m_curl != nullptr;
    }

private:
    bool sendAll(const char* d, size_t n) {
        const u64 deadline = armGetSystemTick() + armNsToTicks(10'000'000'000ULL);
        while (n > 0 && m_curl) {
            size_t sent = 0;
            const CURLcode rc = curl_easy_send(m_curl, d, n, &sent);
            if (rc == CURLE_OK) {
                d += sent;
                n -= sent;
            } else if (rc == CURLE_AGAIN && armGetSystemTick() < deadline) {
                svcSleepThread(2'000'000ULL);
            } else {
                curl_easy_cleanup(m_curl);
                m_curl = nullptr;
                return false;
            }
        }
        return m_curl != nullptr;
    }

    bool sendFrame(int opcode, const unsigned char* d, size_t n) {
        if (!m_curl) return false;
        // Built in newlib's heap: a picture's part is ~100 KB (the small heap is for little things).
        unsigned char* f = static_cast<unsigned char*>(nlMalloc(n + 14));
        if (!f) return false;
        size_t k = 0;
        f[k++] = static_cast<unsigned char>(0x80 | opcode);
        if (n < 126) {
            f[k++] = static_cast<unsigned char>(0x80 | n);
        } else if (n < 65536) {
            f[k++] = 0x80 | 126;
            f[k++] = static_cast<unsigned char>((n >> 8) & 0xFF);
            f[k++] = static_cast<unsigned char>(n & 0xFF);
        } else {
            f[k++] = 0x80 | 127;
            for (int i = 7; i >= 0; --i) f[k++] = static_cast<unsigned char>((static_cast<u64>(n) >> (i * 8)) & 0xFF);
        }
        unsigned char mask[4];
        randomGet(mask, sizeof(mask));
        std::memcpy(f + k, mask, 4);
        k += 4;
        for (size_t i = 0; i < n; ++i) f[k + i] = d[i] ^ mask[i & 3];
        const bool ok = sendAll(reinterpret_cast<const char*>(f), k + n);
        nlFree(f);
        return ok;
    }

    // The frame reader: a header, then its payload (kept if small, else skipped as it streams past).
    bool feed(const char* d, size_t n) {
        while (n > 0) {
            if (m_left == 0 && m_have < 14) { // collecting a header
                m_head[m_have++] = static_cast<unsigned char>(*d++);
                --n;
                if (m_have < 2) continue;
                const unsigned len7 = m_head[1] & 0x7F;
                const size_t need = 2 + (len7 == 126 ? 2 : len7 == 127 ? 8 : 0) + ((m_head[1] & 0x80) ? 4 : 0);
                if (m_have < need) continue;
                u64 len = len7;
                if (len7 == 126) len = (static_cast<u64>(m_head[2]) << 8) | m_head[3];
                if (len7 == 127) {
                    len = 0;
                    for (int i = 0; i < 8; ++i) len = (len << 8) | m_head[2 + i];
                }
                m_op = m_head[0] & 0x0F;
                m_fin = (m_head[0] & 0x80) != 0;
                m_have = 0;
                if (m_op != 0x0) { // a new message (not a continuation)
                    m_message.clear();
                    m_skip = false;
                }
                if (m_message.size() + len > kKeep && m_op <= 0x2) m_skip = true;
                m_left = len;
                if (len == 0 && !frameDone()) return false;
                continue;
            }
            const size_t take = static_cast<size_t>(std::min<u64>(m_left, n));
            if (!m_skip || m_op >= 0x8) m_message.append(d, take);
            else if (m_message.size() < 96) m_message.append(d, std::min<size_t>(take, 96 - m_message.size())); // (its start: "s")
            d += take;
            n -= take;
            m_left -= take;
            if (m_left == 0 && !frameDone()) return false;
        }
        return true;
    }

    bool frameDone() {
        if (m_op == 0x8) return false; // closed
        if (m_op == 0x9) { // ping: pong with the same
            const std::string ping = m_message;
            m_message.clear();
            return sendFrame(0xA, reinterpret_cast<const unsigned char*>(ping.data()), ping.size());
        }
        if (m_op == 0xA) {
            m_message.clear();
            return true;
        }
        if (m_fin) {
            if (m_skip) m_ready.push_back("{\"skipped\":1," + m_message.substr(1 < m_message.size() ? 1 : 0)); // (op and s only)
            else m_ready.push_back(m_message);
            m_message.clear();
            m_skip = false;
        }
        return true;
    }

    CURL* m_curl = nullptr;
    unsigned char m_head[14]{};
    size_t m_have = 0;
    u64 m_left = 0;
    int m_op = 0;
    bool m_fin = true, m_skip = false;
    std::string m_message;
    std::vector<std::string> m_ready;
};

// The game running now (0: none), from the process manager.
inline u64 runningGame() {
    u64 pid = 0, tid = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || R_FAILED(pminfoGetProgramId(&tid, pid))) return 0;
    return tid;
}

// Switch 2 games ported to the Switch 1 (Ounce2NX) are installed under title IDs of their own, so
// neither the console's name for them nor tinfoil's icon is the game's: their names and cover art,
// by the port's title ID (as its sd:/switch/ounce2nx/games/<game>/game.ini says).
struct PortedGame {
    u64 tid;
    const char* name;
    const char* icon;
};
inline constexpr PortedGame kPorted[] = {
    {0x0100289584648000ULL, "Pok\u00e9mon Pokopia", "https://wsrv.nl/?url=upload.wikimedia.org/wikipedia/en/6/6a/Pok%25C3%25A9mon_Pokopia_box_art.png&w=512&h=512&fit=cover&a=top&output=png"},
    {0x01001CD475D56000ULL, "Donkey Kong Bananza", "https://wsrv.nl/?url=upload.wikimedia.org/wikipedia/en/0/01/Donkey_Kong_Bananza_updated_box_art.png&w=512&h=512&fit=cover&a=top&output=png"},
    {0x0100FDE6BB0E2000ULL, "Donkey Kong Bananza", "https://wsrv.nl/?url=upload.wikimedia.org/wikipedia/en/0/01/Donkey_Kong_Bananza_updated_box_art.png&w=512&h=512&fit=cover&a=top&output=png"},
    {0x01001CE75E3C2000ULL, "Mario Kart World", "https://wsrv.nl/?url=upload.wikimedia.org/wikipedia/en/6/65/Mario_Kart_World_Cover_Artwork.png&w=512&h=512&fit=cover&a=top&output=png"},
    {0x01004065F04FC000ULL, "Mario Tennis Fever", "https://wsrv.nl/?url=upload.wikimedia.org/wikipedia/en/1/1a/MarioTennisFever.webp&w=512&h=512&fit=cover&a=top&output=png"},
    {0x01003B3F305EA000ULL, "The Legend of Zelda: Ocarina of Time", "https://wsrv.nl/?url=upload.wikimedia.org/wikipedia/en/7/7a/OcarinaofTime2026.jpeg&w=512&h=512&fit=cover&a=top&output=png"},
    {0x0100F605C3CA0000ULL, "The Legend of Zelda: Ocarina of Time", "https://wsrv.nl/?url=upload.wikimedia.org/wikipedia/en/7/7a/OcarinaofTime2026.jpeg&w=512&h=512&fit=cover&a=top&output=png"},
};
inline const PortedGame* portedGame(u64 tid) {
    for (const PortedGame& p : kPorted)
        if (p.tid == (tid & ~0xFFFULL)) return &p;
    return nullptr;
}

inline std::string gameName(u64 tid) {
    if (const PortedGame* p = portedGame(tid)) return p->name;
    auto* data = static_cast<NsApplicationControlData*>(nlCalloc(1, sizeof(NsApplicationControlData))); // (147 KB)
    if (!data) return {};
    u64 size = 0;
    std::string name;
    if (R_SUCCEEDED(nsGetApplicationControlData(NsApplicationControlSource_Storage, tid & ~0xFFFULL, data, sizeof(*data), &size))) {
        NacpLanguageEntry* entry = nullptr;
        if (R_SUCCEEDED(nacpGetLanguageEntry(&data->nacp, &entry)) && entry) name = entry->name;
    }
    nlFree(data);
    return name;
}

// Its icon as Discord shows external pictures ("mp:external/..."), asked once per game.
inline std::string gameIcon(const Config& cfg, u64 tid) {
    static std::map<u64, std::string> known;
    if (cfg.appId.empty()) return {};
    auto it = known.find(tid);
    if (it != known.end()) return it->second;
    char tinfoil[96];
    std::snprintf(tinfoil, sizeof(tinfoil), "https://tinfoil.media/ti/%016lX/512/512/", static_cast<unsigned long>(tid & ~0xFFFULL));
    const PortedGame* port = portedGame(tid);
    const std::string url = port ? std::string(port->icon) : std::string(tinfoil);
    std::string path;
    const std::string body = api(cfg.token, "/applications/" + cfg.appId + "/external-assets",
                                 std::string("{\"urls\":[") + jsonText(url) + "]}");
    const auto j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_array() && !j.empty() && j[0].is_object()) path = j[0].value("external_asset_path", std::string());
    if (!path.empty()) path = "mp:" + path;
    known[tid] = path;
    return path;
}

// Homebrew: the .nro HomeNX's loader handed over to (hbl_now.txt). It runs inside a borrowed
// game, so without this the status named that game. Older than the game: from before, not this.
inline std::string homebrewNow(long long gameStartSec) {
    constexpr const char* kNow = "sdmc:/config/CardsNX/hbl_now.txt";
    struct stat st;
    if (stat(kNow, &st) != 0 || static_cast<long long>(st.st_mtime) + 10 < gameStartSec) return {};
    FILE* f = std::fopen(kNow, "r");
    if (!f) return {};
    char buf[512] = {};
    std::fgets(buf, sizeof(buf), f);
    std::fclose(f);
    std::string path(buf);
    while (!path.empty() && (path.back() == '\n' || path.back() == '\r')) path.pop_back();
    return path;
}

// NRO forwarders' title IDs: 05 then random digits (0500...: an official app patched to a 05 ID).
inline bool isForwarder(u64 tid) { return (tid >> 56) == 0x05 && (tid >> 48) != 0x0500; }

// An .nro's own name (its NACP, after the code: the ASET header), else its file name.
inline std::string nroName(const std::string& path) {
    std::string name;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        u32 magic = 0, size = 0;
        struct {
            u32 magic, version;
            u64 iconOffset, iconSize, nacpOffset, nacpSize;
        } aset{};
        if (std::fseek(f, 0x10, SEEK_SET) == 0 && std::fread(&magic, 4, 1, f) == 1 && magic == 0x304F524E // "NRO0"
            && std::fseek(f, 0x18, SEEK_SET) == 0 && std::fread(&size, 4, 1, f) == 1
            && std::fseek(f, size, SEEK_SET) == 0 && std::fread(&aset, sizeof(aset), 1, f) == 1
            && aset.magic == 0x54455341 && aset.nacpSize >= sizeof(NacpStruct)) { // "ASET"
            auto* nacp = static_cast<NacpStruct*>(nlCalloc(1, sizeof(NacpStruct)));
            if (nacp && std::fseek(f, static_cast<long>(size + aset.nacpOffset), SEEK_SET) == 0
                && std::fread(nacp, sizeof(NacpStruct), 1, f) == 1) {
                NacpLanguageEntry* entry = nullptr;
                if (R_SUCCEEDED(nacpGetLanguageEntry(nacp, &entry)) && entry) name = entry->name;
            }
            nlFree(nacp);
        }
        std::fclose(f);
    }
    if (name.empty()) {
        name = path.substr(path.find_last_of('/') + 1);
        if (name.size() > 4) name.resize(name.size() - 4);
    }
    return name;
}

// A picture uploaded to the Discord application (Rich Presence > Art Assets) under the game's or
// .nro's name ("ULTRAKILL - NX" is ultrakill_nx, "MagicMonkei" magicmonkei) comes first, for games
// too (an NSP the icon site doesn't know); homebrew without one gets the general "homebrew" one.
// The list of uploaded pictures is public; asked again every 5 minutes.
inline std::string assetKey(const std::string& name) {
    std::string key;
    for (unsigned char ch : name) {
        if (std::isalnum(ch)) key += static_cast<char>(std::tolower(ch));
        else if (!key.empty() && key.back() != '_') key += '_';
    }
    while (!key.empty() && key.back() == '_') key.pop_back();
    return key;
}
// It gives the picture's id: Discord's app pictures are found by id (by name it shows a "?").
inline std::string uploadedIcon(const Config& cfg, const std::string& name, bool homebrew) {
    static std::map<std::string, std::string> ids; // name -> id
    static u64 askedAt = 0;
    if (cfg.appId.empty()) return {};
    const u64 now = armTicksToNs(armGetSystemTick()) / 1'000'000'000ULL;
    if (ids.empty() || now - askedAt > 300) {
        const auto list = nlohmann::json::parse(api(cfg.token, "/oauth2/applications/" + cfg.appId + "/assets"), nullptr, false);
        if (list.is_array()) {
            ids.clear();
            for (const auto& a : list)
                if (a.is_object() && a.contains("id") && a["id"].is_string() && a.contains("name") && a["name"].is_string())
                    ids[a["name"].get<std::string>()] = a["id"].get<std::string>();
        }
        askedAt = now;
    }
    auto idOf = [&](const std::string& key) {
        const auto it = key.empty() ? ids.end() : ids.find(key);
        return it == ids.end() ? std::string() : it->second;
    };
    const std::string id = idOf(assetKey(name));
    return !id.empty() || !homebrew ? id : idOf("homebrew");
}

inline std::string presenceJson(const Config& cfg, const std::string& status, const std::string& name, const std::string& icon,
                                long long startMs) {
    std::string activity = "{\"name\":" + jsonText(name.empty() ? std::string("a game") : name) + ",\"type\":0"
                         + ",\"state\":\"on Nintendo Switch\",\"timestamps\":{\"start\":" + std::to_string(startMs) + "}";
    if (!cfg.appId.empty()) activity += ",\"application_id\":" + jsonText(cfg.appId);
    if (!icon.empty())
        activity += ",\"assets\":{\"large_image\":" + jsonText(icon) + ",\"large_text\":" + jsonText(name) + "}";
    activity += "}";
    return "{\"status\":" + jsonText(status) + ",\"since\":0,\"activities\":[" + activity + "],\"afk\":false}";
}

// The network and curl, started once for this process (the Discord status and the companion app).
inline bool ensureNet() {
    static std::mutex mu;
    static bool up = false;
    std::lock_guard<std::mutex> lk(mu);
    if (up) return true;
    SocketInitConfig net = *socketGetDefaultInitConfig(); // (small buffers: a few messages a minute)
    net.tcp_tx_buf_size = 0x8000;
    net.tcp_rx_buf_size = 0x4000;
    net.tcp_tx_buf_max_size = 0x20000; // (the companion app's screen: a game's video, a few Mbit/s)
    net.tcp_rx_buf_max_size = 0x8000;
    net.udp_tx_buf_size = 0x800;
    net.udp_rx_buf_size = 0x800;
    // Room for 4 connections at once: the companion app's stays open, and the Discord status needs
    // its gateway and an API call beside it (with room for 1, its sockets couldn't open: curl 7).
    net.sb_efficiency = 4;
    net.num_bsd_sessions = 2; // (two threads)
    up = R_SUCCEEDED(socketInitialize(&net));
    if (up) curl_global_init_mem(CURL_GLOBAL_DEFAULT, nlMalloc, nlFree, nlRealloc, nlStrdup, nlCalloc);
    return up;
}

inline void threadFunc(void*) {
    bool netUp = false, pmUp = false;
    Gateway gw;
    Config cfg;
    u64 cfgAt = 0, retryAt = 0, beatAt = 0, beatEvery = 0, hbCheckAt = 0;
    std::string hbPath; // the .nro running now (homebrew), else empty
    u64 shownTid = 0, startedTid = 0;
    long long seq = -1, startMs = 0;
    int failures = 0;
    std::string status = "online", name, icon;
    auto now = []() { return armTicksToNs(armGetSystemTick()) / 1'000'000ULL; }; // ms
    std::vector<std::string> msgs;
    while (g_run.load()) {
        try { // (nothing in here may take HOME down: anything unexpected waits and tries again)
        const u64 t = now();
        if (!pmUp) pmUp = R_SUCCEEDED(pmdmntInitialize()) && R_SUCCEEDED(pminfoInitialize());
        if (t >= cfgAt) {
            cfg = readConfig();
            cfgAt = t + 15000;
        }
        const u64 tid = pmUp ? runningGame() : 0;
        if (!cfg.enabled || cfg.token.empty() || tid == 0) { // nothing to show: signed out (the status goes)
            if (gw.isOpen()) {
                gw.close();
                switchu::FileLog::log("[presence] game closed: signed out");
                plog("game closed: signed out");
            }
            shownTid = 0;
            svcSleepThread(1'000'000'000ULL);
            continue;
        }
        if (tid != startedTid) { // a game started: its name, when, and the account's own status
            startedTid = tid;
            plog("game %016lX started", static_cast<unsigned long>(tid));
            name = gameName(tid);
            plog("its name: %s", name.c_str());
            startMs = static_cast<long long>(std::time(nullptr)) * 1000;
            icon.clear();
            hbPath.clear();
            hbCheckAt = 0;
        }
        if (t >= hbCheckAt) { // homebrew: the .nro by its own name, not the game it borrowed
            hbCheckAt = t + 2000;
            std::string nro = homebrewNow(startMs / 1000);
            if (isForwarder(tid)) nro.clear(); // (a forwarder: its own title, with its picture)
            if (nro != hbPath) {
                hbPath = nro;
                const std::string own = nro.empty() ? std::string() : nroName(nro);
                name = own.size() >= 2 ? own : gameName(tid);
                icon.clear();
                shownTid = 0; // (shown again, signed in already)
                plog("now: %s%s", name.c_str(), nro.empty() ? "" : " (homebrew)");
            }
        }
        if (!gw.isOpen() && t >= retryAt) { // nothing started without room to spare (HOME itself needs it)
            void* probe = std::malloc(3u << 20);
            const bool roomy = probe != nullptr;
            std::free(probe);
            if (!roomy) {
                plog("under 3 MB free: not connecting, trying again in 30 s");
                retryAt = t + 30000;
                svcSleepThread(1'000'000'000ULL);
                continue;
            }
        }
        if (!netUp) {
            plog("starting the network");
            netUp = ensureNet();
            plog(netUp ? "network up" : "network didn't start");
            if (!netUp) {
                svcSleepThread(5'000'000'000ULL);
                continue;
            }
        }
        if (!gw.isOpen()) {
            if (t < retryAt) {
                svcSleepThread(250'000'000ULL);
                continue;
            }
            // Invisible on Discord stays invisible: nothing is shown then.
            plog("asking Discord for your status");
            const auto settings = nlohmann::json::parse(api(cfg.token, "/users/@me/settings"), nullptr, false);
            status = settings.is_object() && settings.contains("status") && settings["status"].is_string()
                ? settings["status"].get<std::string>() : std::string("online");
            if (status == "invisible") {
                retryAt = t + 60000;
                continue;
            }
            plog("status: %s; getting the game's icon", status.c_str());
            if (icon.empty()) icon = uploadedIcon(cfg, name, !hbPath.empty());
            if (icon.empty() && hbPath.empty()) icon = gameIcon(cfg, tid);
            plog("connecting to the gateway");
            if (!gw.open()) {
                plog("the gateway didn't open");
                ++failures;
                retryAt = t + (failures > 8 ? 600000ULL : std::min<u64>(60000, 5000ULL * static_cast<u64>(failures)));
                switchu::FileLog::log("[presence] couldn't reach Discord (try %d)", failures);
                continue;
            }
            seq = -1;
            beatEvery = 0;
            shownTid = 0;
        }
        if (beatEvery && shownTid != tid) { // signed in: another game now
            if (icon.empty()) icon = uploadedIcon(cfg, name, !hbPath.empty());
            if (icon.empty() && hbPath.empty()) icon = gameIcon(cfg, tid);
            gw.sendText("{\"op\":3,\"d\":" + presenceJson(cfg, status, name, icon, startMs) + "}");
            shownTid = tid;
        }
        msgs.clear();
        if (!gw.poll(msgs)) {
            ++failures;
            retryAt = now() + std::min<u64>(60000, 5000ULL * static_cast<u64>(failures));
            continue;
        }
        for (const std::string& m : msgs) {
            const long long s = numberAfter(m, "\"s\"", -1);
            if (s >= 0) seq = s;
            switch (numberAfter(m, "\"op\"", -1)) {
                case 10: { // hello: how often to beat; then sign in, with the game as the status
                    beatEvery = static_cast<u64>(numberAfter(m, "\"heartbeat_interval\"", 41250));
                    beatAt = now() + beatEvery / 2;
                    gw.sendText("{\"op\":2,\"d\":{\"token\":" + jsonText(cfg.token) + ",\"capabilities\":51,\"properties\":"
                                + "{\"os\":\"Linux\",\"browser\":\"Chrome\",\"device\":\"\",\"system_locale\":\"en-US\","
                                + "\"browser_user_agent\":" + jsonText(kUserAgent) + ",\"browser_version\":\"134.0.0.0\","
                                + "\"os_version\":\"\",\"referrer\":\"\",\"referring_domain\":\"\",\"release_channel\":\"stable\"},"
                                + "\"presence\":" + presenceJson(cfg, status, name, icon, startMs) + ",\"compress\":false}}");
                    shownTid = tid;
                    failures = 0;
                    switchu::FileLog::log("[presence] signed in: showing %016lX", static_cast<unsigned long>(tid));
                    plog("signed in, showing %016lX", static_cast<unsigned long>(tid));
                    break;
                }
                case 1: beatAt = 0; break; // asked for a beat now
                case 7:
                case 9: // reconnect / the session isn't valid: sign in again, later each time
                    gw.close();
                    ++failures;
                    retryAt = now() + (failures > 8 ? 600000ULL : std::min<u64>(60000, 5000ULL * static_cast<u64>(failures)));
                    break;
                default: break;
            }
        }
        if (beatEvery && now() >= beatAt) {
            gw.sendText(seq >= 0 ? "{\"op\":1,\"d\":" + std::to_string(seq) + "}" : std::string("{\"op\":1,\"d\":null}"));
            beatAt = now() + beatEvery;
        }
        svcSleepThread(100'000'000ULL);
        } catch (...) {
            gw.close();
            retryAt = now() + 30000;
            switchu::FileLog::log("[presence] something went wrong: trying again in 30 s");
            plog("something went wrong: trying again in 30 s");
            svcSleepThread(1'000'000'000ULL);
        }
    }
    gw.close(); // (the network stays: the companion app may still use it)
    if (pmUp) {
        pminfoExit();
        pmdmntExit();
    }
}

} // namespace detail

inline void start() {
    if (detail::g_started) return;
    detail::g_run.store(true);
    // Low priority, a roomy stack (TLS needs it).
    // Its stack from newlib's heap too (not the 2 MB shared one).
    static void* stack = _memalign_r(_REENT, 0x1000, 0x80000);
    if (stack && R_SUCCEEDED(threadCreate(&detail::g_thread, detail::threadFunc, nullptr, stack, 0x80000, 0x3F, -2))
        && R_SUCCEEDED(threadStart(&detail::g_thread))) {
        detail::g_started = true;
    }
}

inline void stop() {
    if (!detail::g_started) return;
    detail::g_run.store(false);
    threadWaitForExit(&detail::g_thread);
    threadClose(&detail::g_thread);
    detail::g_started = false;
}

} // namespace switchu::daemon::presence
