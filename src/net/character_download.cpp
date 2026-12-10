#include "net/character_download.h"

#include "common/logger.h"
#include "common/map_library.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

namespace df::net {
namespace fs = std::filesystem;
namespace {
constexpr std::size_t kMaxWax = 4u << 20;

std::wstring widen(std::string_view text) { return std::wstring(text.begin(), text.end()); }

// One HTTPS connection to the site, reused for every file.
class Http {
public:
    explicit Http(const std::wstring& host) {
        session_ = WinHttpOpen(L"DFLanCoop", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session_) {
            session_ = WinHttpOpen(L"DFLanCoop", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                   WINHTTP_NO_PROXY_BYPASS, 0);
        }
        if (!session_) return;
        WinHttpSetTimeouts(session_, 10000, 10000, 20000, 20000);
        connection_ = WinHttpConnect(session_, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    }
    ~Http() {
        if (connection_) WinHttpCloseHandle(connection_);
        if (session_) WinHttpCloseHandle(session_);
    }
    Http(const Http&) = delete;
    Http& operator=(const Http&) = delete;

    // The status code, or 0 when the request did not complete. A redirect is not followed: the
    // files are only ever taken from the site itself.
    DWORD get(const std::string& path, std::size_t limit, std::vector<std::uint8_t>& body) {
        body.clear();
        if (!connection_) return 0;
        const auto wide = widen(path);
        HINTERNET request = WinHttpOpenRequest(connection_, L"GET", wide.c_str(), nullptr, WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!request) return 0;
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
        DWORD status{};
        bool ok = WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                  WinHttpReceiveResponse(request, nullptr);
        if (ok) {
            DWORD size = sizeof status;
            ok = WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                     WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) != 0;
        }
        while (ok && status == 200) {
            DWORD available{};
            if (!WinHttpQueryDataAvailable(request, &available)) { ok = false; break; }
            if (!available) break;
            if (body.size() + available > limit) { ok = false; break; }
            const auto at = body.size();
            body.resize(at + available);
            DWORD read{};
            if (!WinHttpReadData(request, body.data() + at, available, &read)) { ok = false; break; }
            body.resize(at + read);
        }
        WinHttpCloseHandle(request);
        return ok ? status : 0;
    }

private:
    HINTERNET session_{}, connection_{};
};

struct PackEntry {
    CharacterId id;
    std::string_view collection, file, name; // https://df-21.net/downloads/assets/<collection>/<file>, kept as df21/<name>
};
constexpr PackEntry kPack[]{
#include "net/df21_soldiers.inc"
};

bool writeFile(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    return static_cast<bool>(file);
}
} // namespace

bool approvedSoldier(CharacterId id) {
    return std::any_of(std::begin(kPack), std::end(kPack), [&](const PackEntry& entry) { return entry.id == id; });
}

std::size_t prunePack(const fs::path& folder) {
    std::error_code error;
    if (!fs::is_directory(folder, error)) return 0;
    std::set<std::string> removed;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        std::string extension;
        try {
            extension = it->path().extension().string();
        } catch (const std::exception&) {
            continue;
        }
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return std::tolower(c); });
        std::error_code status;
        if (extension != ".wax" || !it->is_regular_file(status)) continue;
        const auto hash = sha256File(it->path());
        std::ifstream file(it->path(), std::ios::binary);
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        file.close();
        if (hash && approvedSoldier(characterId(*hash)) && compatibleCharacter(bytes)) continue;
        if (fs::remove(it->path(), status)) removed.insert(it->path().filename().string());
    }
    // Left over from versions that fetched the whole catalog.
    std::error_code status;
    fs::remove(folder / "checked.txt", status);
    fs::remove(folder / "download.part", status);
    if (!removed.empty()) {
        Logger::instance().write(LogLevel::info, "Character pack: removed " + std::to_string(removed.size()) +
                                                     " files that are not kept any more");
    }
    return removed.size();
}

std::size_t packSize() { return std::size(kPack); }

CharacterDownloader::CharacterDownloader(CharacterLibrary& library, std::wstring host)
    : library_(library), host_(std::move(host)) {}

CharacterDownloader::~CharacterDownloader() {
    thread_.request_stop();
}

bool CharacterDownloader::running() const {
    std::scoped_lock lock(mutex_);
    return status_.state == State::catalog || status_.state == State::files;
}

CharacterDownloader::Status CharacterDownloader::status() const {
    std::scoped_lock lock(mutex_);
    return status_;
}

void CharacterDownloader::set(State state, Text error) {
    std::scoped_lock lock(mutex_);
    status_.state = state;
    status_.error = error;
}

void CharacterDownloader::cancel() { thread_.request_stop(); }

bool CharacterDownloader::start() {
    if (running()) return false;
    thread_ = std::jthread(); // joins the finished run
    {
        std::scoped_lock lock(mutex_);
        status_ = {State::catalog, 0, 0, 0, 0, Text::None};
    }
    thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
    return true;
}

void CharacterDownloader::run(std::stop_token stop) {
    const fs::path folder = library_.directory() / "df21";
    std::error_code error;
    fs::create_directories(folder, error);
    if (error) {
        set(State::failed, Text::CharactersWriteFailed);
        return;
    }
    prunePack(folder);
    library_.refresh();
    {
        std::scoped_lock lock(mutex_);
        status_.state = State::files;
        status_.total = std::size(kPack);
    }
    // Only the hand-picked files are requested, straight from their address; each must be exactly the file
    // that was reviewed.
    Http http(host_);
    std::vector<std::uint8_t> body;
    std::size_t sinceRefresh{}, streak{};
    for (const auto& entry : kPack) {
        if (stop.stop_requested()) {
            library_.refresh();
            set(State::cancelled);
            return;
        }
        bool added{}, failed{};
        if (!library_.find(entry.id)) {
            const auto code = http.get("/downloads/assets/" + std::string(entry.collection) + "/" + std::string(entry.file), kMaxWax, body);
            if (code == 200) {
                streak = 0;
                const auto part = folder / "download.part";
                std::error_code status;
                const auto hash = writeFile(part, body) ? sha256File(part) : std::nullopt;
                if (hash && characterId(*hash) == entry.id && compatibleCharacter(body) &&
                    !(fs::rename(part, folder / std::string(entry.name), status), static_cast<bool>(status))) {
                    added = true;
                } else {
                    fs::remove(part, status);
                    failed = true; // changed on the site since it was reviewed
                }
            } else if (code == 404) {
                failed = true;
            } else {
                failed = true;
                if (++streak >= 5) {
                    library_.refresh();
                    set(State::failed, Text::CharactersOffline);
                    return;
                }
            }
        }
        {
            std::scoped_lock lock(mutex_);
            ++status_.checked;
            status_.added += added;
            status_.failed += failed;
        }
        if (added && ++sinceRefresh >= 20) {
            library_.refresh();
            sinceRefresh = 0;
        }
    }
    library_.refresh();
    Logger::instance().write(LogLevel::info, "Character download finished: " + std::to_string(status().added) + " added, " +
                                                 std::to_string(status().failed) + " not available");
    set(State::done);
}
} // namespace df::net
