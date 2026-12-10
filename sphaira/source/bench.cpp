#include "bench.hpp"

#include "app.hpp"
#include "defines.hpp"
#include "dumper.hpp"
#include "evman.hpp"
#include "log.hpp"
#include "platform.hpp"
#include "title_info.hpp"
#include "utils/thread.hpp"

#include "ui/menus/game_menu.hpp"
#include "ui/menus/usb_menu.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace sphaira::bench {
namespace {

constexpr u16 PORT = 6100;
constexpr size_t MAX_LINE = 4096;
constexpr u64 IDLE_TIMEOUT_NS = 300ULL * 1000000000ULL;
constexpr int MAIN_TIMEOUT_MS = 10000;
constexpr int TITLES_TIMEOUT_MS = 60000;
constexpr int POLL_SLICE_MS = 100;
constexpr const char* KEY_PATH = "/config/sphaira/bench.key";

enum class ClientState {
    Keep,
    Close,
    Reboot,
};

struct Client {
    std::string nonce{};
    std::string buf{};
    bool authed{};
    u64 last_activity{};
};

struct Action {
    std::string line{};
    ClientState state{ClientState::Keep};
    // sleep before closing, slows down guessing.
    bool delay{};
};

Thread g_thread{};
bool g_running{};
int g_listen{-1};
u8 g_key[32]{};
std::atomic_bool g_stop{};
// a bench started export is still on screen.
std::atomic_bool g_export_busy{};
// the bench opened usb install screen is still on screen.
std::atomic_bool g_install_busy{};

auto NowNs() -> u64 {
    return armTicksToNs(armGetSystemTick());
}

auto HexEncode(const u8* data, size_t size) -> std::string {
    static constexpr char DIGITS[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; i++) {
        out += DIGITS[data[i] >> 4];
        out += DIGITS[data[i] & 0xF];
    }
    return out;
}

auto HexValue(char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// exactly 64 hex chars, one trailing newline / whitespace allowed.
auto LoadKey() -> bool {
    auto f = std::fopen(KEY_PATH, "rb");
    if (!f) {
        return false;
    }

    char buf[128];
    const auto len = std::fread(buf, 1, sizeof(buf), f);
    std::fclose(f);

    std::string_view sv{buf, len};
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }

    if (sv.size() != sizeof(g_key) * 2) {
        return false;
    }

    for (size_t i = 0; i < sizeof(g_key); i++) {
        const auto hi = HexValue(sv[i * 2]);
        const auto lo = HexValue(sv[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        g_key[i] = static_cast<u8>(hi << 4 | lo);
    }

    return true;
}

// no early out, the comparison time must not depend on how much matched.
auto ConstantTimeEquals(std::string_view a, std::string_view b) -> bool {
    if (a.size() != b.size()) {
        return false;
    }

    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); i++) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

auto MakeNonce() -> std::string {
    u8 bytes[16];
    randomGet(bytes, sizeof(bytes));
    return HexEncode(bytes, sizeof(bytes));
}

auto JsonEscape(std::string_view in) -> std::string {
    std::string out;
    out.reserve(in.size());
    for (const auto c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

auto Ok(const std::string& json) -> std::string {
    return "OK " + json + "\n";
}

auto Err(const char* error) -> std::string {
    return std::string{"ERR {\"error\":\""} + error + "\"}\n";
}

auto ErrRc(const char* error, Result rc) -> std::string {
    return std::string{"ERR {\"error\":\""} + error + "\",\"result\":" + std::to_string(static_cast<u32>(rc)) + "}\n";
}

// runs fn on the main thread and waits for its reply line.
auto RunOnMain(std::function<std::string()> fn, int timeout_ms = MAIN_TIMEOUT_MS) -> std::string {
    auto prom = std::make_shared<std::promise<std::string>>();
    auto fut = prom->get_future();

    evman::push(evman::CallbackEventData{[prom, fn = std::move(fn)]() {
        prom->set_value(fn());
    }, {}}, false);

    for (int waited = 0; waited < timeout_ms; waited += POLL_SLICE_MS) {
        if (g_stop) {
            return Err("shutdown");
        }

        if (fut.wait_for(std::chrono::milliseconds(POLL_SLICE_MS)) == std::future_status::ready) {
            return fut.get();
        }
    }

    return Err("timeout");
}

auto ParseId(std::string_view sv, u64& out) -> bool {
    if (sv.size() != 16) {
        return false;
    }

    u64 value{};
    for (const auto c : sv) {
        const auto v = HexValue(c);
        if (v < 0) {
            return false;
        }
        value = value << 4 | static_cast<u64>(v);
    }

    out = value;
    return true;
}

auto ParseContentFlags(std::string_view what, u32& out) -> bool {
    if (what == "all") out = title::ContentFlag_All;
    else if (what == "application") out = title::ContentFlag_Application;
    else if (what == "patch") out = title::ContentFlag_Patch;
    else if (what == "addon") out = title::ContentFlag_AddOnContent;
    else if (what == "datapatch") out = title::ContentFlag_DataPatch;
    else return false;
    return true;
}

auto VersionJson() -> std::string {
    return "\"bench\":1,\"version\":\"" + JsonEscape(APP_DISPLAY_VERSION) + "\"";
}

// everything below the Main* functions runs on the main thread.

auto MainStatus() -> std::string {
    const auto busy = g_export_busy.load() || g_install_busy.load();
    return Ok("{" + VersionJson() +
        ",\"application_mode\":" + (App::IsApplication() ? "true" : "false") +
        ",\"mtp\":" + (App::GetMtpEnable() ? "true" : "false") +
        ",\"busy\":" + (busy ? "true" : "false") + "}");
}

auto MainTitles() -> std::string {
    Result rc;
    if (R_FAILED(rc = title::Init())) {
        return ErrRc("title_init", rc);
    }
    ON_SCOPE_EXIT(title::Exit());

    std::vector<u64> ids;
    if (R_FAILED(rc = title::ForEachApplicationRecord([&ids](std::span<const NsApplicationRecord> records) {
        for (const auto& r : records) {
            ids.push_back(r.application_id);
        }
    }))) {
        return ErrRc("list_failed", rc);
    }

    std::string out = "{\"titles\":[";
    bool first = true;
    for (const auto id : ids) {
        std::string name;
        if (const auto data = title::Get(id); data && data->status == title::NacpLoadStatus::Loaded) {
            name = data->lang.name;
        }

        char idbuf[17];
        std::snprintf(idbuf, sizeof(idbuf), "%016lx", id);

        if (!first) {
            out += ',';
        }
        first = false;
        out += "{\"id\":\"";
        out += idbuf;
        out += "\",\"name\":\"" + JsonEscape(name) + "\"}";
    }
    out += "]}";
    return Ok(out);
}

auto MainExport(u64 id, u32 flags) -> std::string {
    // the same check the export menu entry uses.
    if (!App::IsApplication()) {
        return Err("not_application_mode");
    }

    if (g_export_busy || g_install_busy) {
        return Err("busy");
    }

    Result rc;
    if (R_FAILED(rc = title::Init())) {
        return ErrRc("title_init", rc);
    }

    // the nsp sources borrow the ncm storages, so title stays initialised until the job ends.
    bool keep_title = false;
    ON_SCOPE_EXIT(if (!keep_title) title::Exit());

    title::MetaEntries all;
    if (R_FAILED(title::GetMetaEntries(id, all)) || all.empty()) {
        return Err("unknown_title");
    }

    std::vector<ui::menu::game::Entry> targets(1);
    targets[0].app_id = id;

    std::vector<ui::menu::game::NspEntry> entries;
    rc = ui::menu::game::BuildNspEntriesForTargets(targets, flags, false, entries);
    if (rc == Result_GameNoNspEntriesBuilt || (R_SUCCEEDED(rc) && entries.empty())) {
        return Err("nothing_to_export");
    } else if (R_FAILED(rc)) {
        return ErrRc("build_failed", rc);
    }

    dump::DumpLocation location{};
    location.entry.type = dump::DumpLocationType_Usb;
    location.entry.index = 0;

    g_export_busy = true;
    keep_title = true;
    ui::menu::game::DumpNsp(entries, false, &location, [](Result rc) {
        log_write("[BENCH] export finished: 0x%X\n", rc);
        g_export_busy = false;
        title::Exit();
    });

    return Ok("{\"started\":true,\"files\":" + std::to_string(entries.size()) + "}");
}

auto MainInstallUsb() -> std::string {
    if (!platform::SupportsInstall || !platform::SupportsUsbInstall) {
        return Err("unsupported");
    }

    if (g_export_busy || g_install_busy) {
        return Err("busy");
    }

    g_install_busy = true;
    App::Push<ui::menu::usb::Menu>(0u);
    return Ok("{\"started\":true}");
}

auto MainMtp(bool enable) -> std::string {
    App::SetMtpEnable(enable);
    return Ok(std::string{"{\"mtp\":"} + (App::GetMtpEnable() ? "true" : "false") + "}");
}

auto Split(std::string_view line) -> std::vector<std::string> {
    std::vector<std::string> out;
    size_t pos = 0;
    while (true) {
        const auto next = line.find(' ', pos);
        if (next == std::string_view::npos) {
            out.emplace_back(line.substr(pos));
            break;
        }
        out.emplace_back(line.substr(pos, next - pos));
        pos = next + 1;
    }
    return out;
}

auto HandleAuth(Client& c, const std::vector<std::string>& parts) -> Action {
    u8 mac[32];
    hmacSha256CalculateMac(mac, g_key, sizeof(g_key), c.nonce.data(), c.nonce.size());
    const auto expected = HexEncode(mac, sizeof(mac));

    if (parts.size() != 2 || !ConstantTimeEquals(parts[1], expected)) {
        log_write("[BENCH] auth failed\n");
        return {Err("auth"), ClientState::Close, true};
    }

    c.authed = true;
    log_write("[BENCH] client authenticated\n");
    return {"OK {}\n"};
}

auto HandleCommand(const std::vector<std::string>& parts) -> Action {
    auto cmd = parts[0];
    std::transform(cmd.begin(), cmd.end(), cmd.begin(), [](unsigned char ch) { return std::toupper(ch); });
    const auto argc = parts.size() - 1;

    if (cmd == "PING") {
        if (argc) return {Err("bad_args")};
        return {Ok("{" + VersionJson() + "}")};
    } else if (cmd == "STATUS") {
        if (argc) return {Err("bad_args")};
        return {RunOnMain(MainStatus)};
    } else if (cmd == "TITLES") {
        if (argc) return {Err("bad_args")};
        return {RunOnMain(MainTitles, TITLES_TIMEOUT_MS)};
    } else if (cmd == "EXPORT") {
        u64 id;
        u32 flags;
        if (argc != 2 || !ParseId(parts[1], id) || !ParseContentFlags(parts[2], flags)) {
            return {Err("bad_args")};
        }
        return {RunOnMain([id, flags]() { return MainExport(id, flags); })};
    } else if (cmd == "INSTALL") {
        if (argc != 1 || parts[1] != "usb") return {Err("bad_args")};
        return {RunOnMain(MainInstallUsb)};
    } else if (cmd == "MTP") {
        if (argc != 1 || (parts[1] != "on" && parts[1] != "off")) return {Err("bad_args")};
        const auto enable = parts[1] == "on";
        return {RunOnMain([enable]() { return MainMtp(enable); })};
    } else if (cmd == "REBOOT") {
        if (argc != 1 || parts[1] != "payload") return {Err("bad_args")};
        return {"OK {}\n", ClientState::Reboot};
    } else if (cmd == "QUIT") {
        if (argc) return {Err("bad_args")};
        return {"OK {}\n", ClientState::Close};
    }

    return {Err("unknown_command")};
}

auto HandleLine(Client& c, std::string_view line) -> Action {
    const auto parts = Split(line);

    if (!c.authed) {
        auto cmd = parts[0];
        std::transform(cmd.begin(), cmd.end(), cmd.begin(), [](unsigned char ch) { return std::toupper(ch); });
        if (cmd != "AUTH") {
            return {Err("auth"), ClientState::Close, true};
        }
        return HandleAuth(c, parts);
    }

    return HandleCommand(parts);
}

auto SetNonBlocking(int fd) -> bool {
    const auto flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) >= 0;
}

auto SendAll(int fd, std::string_view data) -> bool {
    size_t sent = 0;
    int stalled_ms = 0;
    while (sent < data.size()) {
        if (g_stop) {
            return false;
        }

        const auto rc = send(fd, data.data() + sent, data.size() - sent, 0);
        if (rc > 0) {
            sent += static_cast<size_t>(rc);
            stalled_ms = 0;
            continue;
        }

        if (rc < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return false;
        }

        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        poll(&pfd, 1, POLL_SLICE_MS);
        stalled_ms += POLL_SLICE_MS;
        if (stalled_ms >= 10000) {
            return false;
        }
    }
    return true;
}

void RebootToPayload() {
    log_write("[BENCH] rebooting\n");

    // keeps the sd card consistent, as the normal exit does.
    if (auto fs = fsdevGetDeviceFileSystem("sdmc:")) {
        fsFsCommit(fs);
    }

    Result rc;
    if (R_FAILED(rc = bpcInitialize())) {
        log_write("[BENCH] bpcInitialize failed: 0x%X\n", rc);
        return;
    }
    ON_SCOPE_EXIT(bpcExit());

    if (R_FAILED(rc = bpcRebootSystem())) {
        log_write("[BENCH] bpcRebootSystem failed: 0x%X\n", rc);
    }
}

// returns what to do with the connection.
auto ReadClient(int fd, Client& c) -> ClientState {
    char buf[1024];
    const auto n = recv(fd, buf, sizeof(buf), 0);
    if (n == 0) {
        return ClientState::Close;
    } else if (n < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? ClientState::Keep : ClientState::Close;
    }

    c.last_activity = NowNs();
    c.buf.append(buf, static_cast<size_t>(n));

    while (true) {
        const auto nl = c.buf.find('\n');
        if (nl == std::string::npos) {
            // no end of line yet, and already too long.
            return c.buf.size() > MAX_LINE ? ClientState::Close : ClientState::Keep;
        }

        if (nl > MAX_LINE) {
            return ClientState::Close;
        }

        std::string line = c.buf.substr(0, nl);
        c.buf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        const auto action = HandleLine(c, line);
        if (!SendAll(fd, action.line)) {
            return ClientState::Close;
        }

        if (action.delay) {
            svcSleepThread(1'000'000'000LL);
        }

        if (action.state != ClientState::Keep) {
            return action.state;
        }
    }
}

void CloseClient(int& fd) {
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
        fd = -1;
    }
}

void ServerLoop(void*) {
    int client = -1;
    Client state{};

    while (!g_stop) {
        pollfd pfds[2]{};
        pfds[0].fd = g_listen;
        pfds[0].events = POLLIN;
        const bool had_client = client >= 0;
        if (had_client) {
            pfds[1].fd = client;
            pfds[1].events = POLLIN;
        }

        const auto rc = poll(pfds, had_client ? 2 : 1, POLL_SLICE_MS);
        if (rc < 0) {
            if (errno != EINTR) {
                svcSleepThread(100'000'000LL);
            }
            continue;
        }

        if (rc > 0 && (pfds[0].revents & POLLIN)) {
            const auto fd = accept(g_listen, nullptr, nullptr);
            if (fd >= 0) {
                SetNonBlocking(fd);
                if (client >= 0) {
                    SendAll(fd, Err("busy"));
                    close(fd);
                } else {
                    client = fd;
                    state = {};
                    state.nonce = MakeNonce();
                    state.last_activity = NowNs();
                    if (!SendAll(client, "SPHAIRA-BENCH 1 " + state.nonce + "\n")) {
                        CloseClient(client);
                    }
                }
            }
        }

        if (client < 0) {
            continue;
        }

        auto result = ClientState::Keep;
        if (had_client && rc > 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            result = ReadClient(client, state);
        } else if (NowNs() - state.last_activity > IDLE_TIMEOUT_NS) {
            log_write("[BENCH] idle timeout\n");
            result = ClientState::Close;
        }

        if (result != ClientState::Keep) {
            CloseClient(client);
            if (result == ClientState::Reboot) {
                // let the reply reach the host first.
                svcSleepThread(300'000'000LL);
                RebootToPayload();
            }
        }
    }

    CloseClient(client);
}

} // namespace

void Init() {
    if (g_running) {
        return;
    }

    if (!LoadKey()) {
        log_write("[BENCH] no valid %s (64 hex chars), channel disabled\n", KEY_PATH);
        return;
    }

    g_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen < 0) {
        log_write("[BENCH] socket failed: %d\n", errno);
        return;
    }

    const int yes = 1;
    setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PORT);

    if (bind(g_listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(g_listen, 2) < 0 || !SetNonBlocking(g_listen)) {
        log_write("[BENCH] bind/listen failed: %d\n", errno);
        close(g_listen);
        g_listen = -1;
        return;
    }

    g_stop = false;
    g_export_busy = false;
    g_install_busy = false;

    Result rc;
    if (R_FAILED(rc = utils::CreateThread(&g_thread, ServerLoop, nullptr))) {
        log_write("[BENCH] failed to create thread: 0x%X\n", rc);
        close(g_listen);
        g_listen = -1;
        return;
    }

    if (R_FAILED(rc = threadStart(&g_thread))) {
        log_write("[BENCH] failed to start thread: 0x%X\n", rc);
        threadClose(&g_thread);
        close(g_listen);
        g_listen = -1;
        return;
    }

    g_running = true;
    log_write("[BENCH] listening on port %u\n", PORT);
}

void ExitSignal() {
    g_stop = true;
}

void Exit() {
    if (!g_running) {
        return;
    }

    g_stop = true;
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);

    if (g_listen >= 0) {
        close(g_listen);
        g_listen = -1;
    }

    std::memset(g_key, 0, sizeof(g_key));
    g_running = false;
    log_write("[BENCH] exited\n");
}

void OnInstallScreenClosed() {
    g_install_busy = false;
}

} // namespace sphaira::bench
