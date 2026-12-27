// Голосовой чат по локальной сети / Radmin VPN.
// Один человек создаёт комнату (сервер пересылает звук), остальные подключаются по IP.
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <conio.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <opus.h>
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#include "miniaudio.h"

constexpr int RATE = 48000;
constexpr int FRAME = 960;              // 20 мс
constexpr uint16_t MAGIC = 0x5643;
constexpr uint8_t VERSION = 1;
constexpr size_t MAX_CLIENTS = 16;
constexpr size_t MAX_PACKET = 1400;
constexpr size_t MAX_NICK = 32;         // в байтах
constexpr uint8_t F_MUTED = 1, F_DEAF = 2;

enum : uint8_t { PKT_JOIN = 1, PKT_AUDIO, PKT_ROSTER, PKT_LEAVE, PKT_FULL, PKT_FIND, PKT_ROOM };

#pragma pack(push, 1)
struct Header { uint16_t magic; uint8_t type, version; uint32_t id, seq; };
#pragma pack(pop)

static uint64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static std::vector<uint8_t> makePacket(uint8_t type, uint32_t id, uint32_t seq,
                                       const void* data = nullptr, size_t len = 0) {
    Header h{MAGIC, type, VERSION, id, seq};
    std::vector<uint8_t> p(sizeof h + len);
    memcpy(p.data(), &h, sizeof h);
    if (len) memcpy(p.data() + sizeof h, data, len);
    return p;
}

// Чужие ники выводятся в консоль, поэтому выкидываем управляющие символы
static std::string cleanNick(const char* s, size_t len) {
    std::string r;
    for (size_t i = 0; i < len && r.size() < MAX_NICK; ++i)
        if ((uint8_t)s[i] >= 32 && s[i] != 127) r += s[i];
    return r.empty() ? "???" : r;
}

static SOCKET makeUdpSocket() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    // без этого Windows рвёт recvfrom, если кто-то из клиентов закрылся
    BOOL off = FALSE; DWORD ret = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
    DWORD timeout = 200;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof timeout);
    return s;
}

// ---------------------------------------------------------------- сервер
struct Server {
    struct Client { sockaddr_in addr; uint32_t id; std::string nick; uint8_t flags; uint64_t seen; };
    SOCKET sock = INVALID_SOCKET;
    std::map<uint64_t, Client> clients;
    uint32_t nextId = 1;
    std::string name;                 // ник создателя, виден при поиске
    uint32_t roomId = (uint32_t)nowMs() ^ (GetCurrentProcessId() << 16);
    std::atomic<bool> running{false};
    std::thread thread;

    bool start(uint16_t port) {
        sock = makeUdpSocket();
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = INADDR_ANY;
        if (sock == INVALID_SOCKET || bind(sock, (sockaddr*)&a, sizeof a) != 0) return false;
        running = true;
        thread = std::thread(&Server::loop, this);
        return true;
    }

    void stop() {
        running = false;
        if (thread.joinable()) thread.join();
        if (sock != INVALID_SOCKET) closesocket(sock);
    }

    void send(const sockaddr_in& a, const void* d, size_t n) {
        sendto(sock, (const char*)d, (int)n, 0, (const sockaddr*)&a, sizeof a);
    }

    void sendRoster() {
        std::vector<uint8_t> body(5);
        body[4] = (uint8_t)clients.size();
        for (auto& [k, c] : clients) {
            uint8_t rec[6];
            memcpy(rec, &c.id, 4);
            rec[4] = c.flags;
            rec[5] = (uint8_t)c.nick.size();
            body.insert(body.end(), rec, rec + 6);
            body.insert(body.end(), c.nick.begin(), c.nick.end());
        }
        for (auto& [k, c] : clients) {
            memcpy(body.data(), &c.id, 4);      // каждому сообщаем его собственный id
            auto p = makePacket(PKT_ROSTER, 0, 0, body.data(), body.size());
            send(c.addr, p.data(), p.size());
        }
    }

    void loop() {
        uint8_t buf[MAX_PACKET];
        uint64_t lastRoster = 0;
        while (running) {
            sockaddr_in from{};
            int flen = sizeof from;
            int n = recvfrom(sock, (char*)buf, sizeof buf, 0, (sockaddr*)&from, &flen);
            uint64_t now = nowMs();
            Header h;
            if (n >= (int)sizeof h && (memcpy(&h, buf, sizeof h), h.magic == MAGIC) && h.version == VERSION) {
                uint64_t key = ((uint64_t)from.sin_addr.s_addr << 16) | from.sin_port;
                auto it = clients.find(key);
                if (h.type == PKT_FIND) {
                    std::string body(1, (char)clients.size());
                    body += name;
                    auto p = makePacket(PKT_ROOM, roomId, 0, body.data(), body.size());
                    send(from, p.data(), p.size());
                    continue;
                }
                if (h.type == PKT_JOIN && n > (int)sizeof h) {
                    if (it == clients.end()) {
                        if (clients.size() >= MAX_CLIENTS) {
                            auto p = makePacket(PKT_FULL, 0, 0);
                            send(from, p.data(), p.size());
                            continue;
                        }
                        it = clients.emplace(key, Client{from, nextId++, "", 0, now}).first;
                        lastRoster = 0;
                    }
                    it->second.flags = buf[sizeof h];
                    it->second.nick = cleanNick((char*)buf + sizeof h + 1, n - sizeof h - 1);
                    it->second.seen = now;
                } else if (h.type == PKT_AUDIO && it != clients.end()) {
                    it->second.seen = now;
                    h.id = it->second.id;           // id ставит сервер, подделать нельзя
                    memcpy(buf, &h, sizeof h);
                    for (auto& [k, c] : clients)
                        if (k != key && !(c.flags & F_DEAF)) send(c.addr, buf, n);
                } else if (h.type == PKT_LEAVE && it != clients.end()) {
                    clients.erase(it);
                    lastRoster = 0;
                }
            }
            if (now - lastRoster >= 500) {
                for (auto it = clients.begin(); it != clients.end();)
                    it = now - it->second.seen > 5000 ? clients.erase(it) : std::next(it);
                sendRoster();
                lastRoster = now;
            }
        }
    }
};

// ---------------------------------------------------------------- поиск комнат
struct Room { std::string ip, name; uint32_t id; int people; };

// Один широковещательный пакет в каждую сеть (домашняя, Radmin и т.д.).
// Пинговать адреса по одному нельзя: в сети Radmin 26.0.0.0/8 их 16 миллионов.
static std::vector<Room> findRooms(uint16_t port) {
    std::vector<std::pair<uint32_t, uint32_t>> targets{{INADDR_ANY, inet_addr("127.0.0.1")},
                                                       {INADDR_ANY, INADDR_BROADCAST}};
    ULONG size = 0;
    GetAdaptersInfo(nullptr, &size);
    std::vector<uint8_t> mem(size + 1);
    auto* first = (IP_ADAPTER_INFO*)mem.data();
    if (size && GetAdaptersInfo(first, &size) == NO_ERROR)
        for (auto* a = first; a; a = a->Next)
            for (IP_ADDR_STRING* i = &a->IpAddressList; i; i = i->Next) {
                uint32_t ip = inet_addr(i->IpAddress.String), mask = inet_addr(i->IpMask.String);
                if (ip != INADDR_ANY && ip != INADDR_NONE) targets.push_back({ip, ip | ~mask});
            }

    std::vector<SOCKET> socks;
    auto ping = makePacket(PKT_FIND, 0, 0);
    for (auto& [local, dest] : targets) {
        SOCKET s = makeUdpSocket();
        if (s == INVALID_SOCKET) continue;
        BOOL on = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&on, sizeof on);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = local;              // чтобы пакет ушёл именно через этот адаптер
        bind(s, (sockaddr*)&a, sizeof a);
        a.sin_addr.s_addr = dest;
        a.sin_port = htons(port);
        sendto(s, (const char*)ping.data(), (int)ping.size(), 0, (sockaddr*)&a, sizeof a);
        socks.push_back(s);
    }

    std::vector<Room> rooms;
    uint64_t until = nowMs() + 1500;
    while (nowMs() < until) {
        fd_set set;
        FD_ZERO(&set);
        SOCKET top = 0;
        for (SOCKET s : socks) { FD_SET(s, &set); top = std::max(top, s); }
        timeval tv{0, 100000};
        if (select((int)top + 1, &set, nullptr, nullptr, &tv) <= 0) continue;
        for (SOCKET s : socks) {
            if (!FD_ISSET(s, &set)) continue;
            uint8_t buf[MAX_PACKET];
            sockaddr_in from{};
            int flen = sizeof from;
            int n = recvfrom(s, (char*)buf, sizeof buf, 0, (sockaddr*)&from, &flen);
            Header h;
            if (n < (int)sizeof h + 1) continue;
            memcpy(&h, buf, sizeof h);
            if (h.magic != MAGIC || h.version != VERSION || h.type != PKT_ROOM) continue;
            // одна комната может ответить через несколько адаптеров
            if (std::any_of(rooms.begin(), rooms.end(), [&](const Room& r) { return r.id == h.id; })) continue;
            rooms.push_back({inet_ntoa(from.sin_addr),
                             cleanNick((char*)buf + sizeof h + 1, n - sizeof h - 1), h.id, buf[sizeof h]});
        }
    }
    for (SOCKET s : socks) closesocket(s);
    return rooms;
}

// ---------------------------------------------------------------- клиент
struct Peer {
    std::string nick = "???";
    uint8_t flags = 0;
    OpusDecoder* dec = nullptr;
    std::map<uint32_t, std::vector<uint8_t>> jitter;    // пакеты по порядку номеров
    std::vector<int16_t> pcm;
    uint32_t next = 0;
    bool buffering = true;
    uint64_t lastAudio = 0;

    Peer() { int e; dec = opus_decoder_create(RATE, 1, &e); }
    ~Peer() { opus_decoder_destroy(dec); }
    Peer(const Peer&) = delete;

    // Достаём из буфера очередные 20 мс звука
    bool pull() {
        if (buffering) {
            if (jitter.size() < 3) return false;        // копим 60 мс запаса
            next = jitter.begin()->first;
            buffering = false;
        }
        if (jitter.empty()) { buffering = true; return false; }
        while (jitter.size() > 10) jitter.erase(jitter.begin());   // не даём задержке расти
        if (jitter.begin()->first > next + 5 || jitter.size() >= 10) next = jitter.begin()->first;

        int16_t out[FRAME];
        int n;
        auto it = jitter.find(next);
        if (it != jitter.end()) {
            n = opus_decode(dec, it->second.data(), (int)it->second.size(), out, FRAME, 0);
            jitter.erase(it);
        } else if ((it = jitter.find(next + 1)) != jitter.end()) {
            // пакет потерялся: восстанавливаем по избыточным данным из следующего (FEC)
            n = opus_decode(dec, it->second.data(), (int)it->second.size(), out, FRAME, 1);
        } else {
            n = opus_decode(dec, nullptr, 0, out, FRAME, 0);
        }
        ++next;
        if (n > 0) pcm.insert(pcm.end(), out, out + n);
        return n > 0;
    }
};

struct Client {
    SOCKET sock = INVALID_SOCKET;
    std::string nick;
    std::atomic<bool> running{false}, muted{false}, deaf{false}, ptt{false}, talking{false}, full{false};
    std::atomic<int> gate{-45}, level{-90}, volume{100};
    std::atomic<uint32_t> myId{0};
    std::atomic<uint64_t> lastRoster{0};
    std::mutex lock;                        // защищает peers
    std::map<uint32_t, Peer> peers;
    std::thread thread;

    OpusEncoder* enc = nullptr;
    std::vector<int16_t> mic, previous;
    uint32_t seq = 0;
    int hangover = 0;

    ma_device capture{}, playback{};
    bool hasCapture = false, hasPlayback = false;

    bool connectTo(const std::string& host, uint16_t port) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) return false;
        sock = makeUdpSocket();
        bool ok = sock != INVALID_SOCKET && connect(sock, res->ai_addr, (int)res->ai_addrlen) == 0;
        freeaddrinfo(res);
        return ok;
    }

    void sendRaw(const std::vector<uint8_t>& p) { ::send(sock, (const char*)p.data(), (int)p.size(), 0); }

    void sendJoin() {
        std::string body(1, (char)((muted ? F_MUTED : 0) | (deaf ? F_DEAF : 0)));
        body += nick;
        sendRaw(makePacket(PKT_JOIN, 0, 0, body.data(), body.size()));
    }

    void sendFrame(const std::vector<int16_t>& frame) {
        uint8_t out[1000];
        int n = opus_encode(enc, frame.data(), FRAME, out, sizeof out);
        if (n > 0) sendRaw(makePacket(PKT_AUDIO, 0, seq++, out, n));
    }

    // вызывается из аудиопотока с данными микрофона
    void onMic(const int16_t* in, size_t count) {
        mic.insert(mic.end(), in, in + count);
        while (mic.size() >= FRAME) {
            std::vector<int16_t> frame(mic.begin(), mic.begin() + FRAME);
            mic.erase(mic.begin(), mic.begin() + FRAME);

            double sum = 0;
            for (int16_t v : frame) sum += (double)v * v;
            int db = (int)(20 * log10(sqrt(sum / FRAME) / 32768 + 1e-9));
            level = std::max(db, -90);

            bool open;
            if (ptt) {
                open = (GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0;
                hangover = 0;
            } else {
                if (db > gate) hangover = 20;           // держим микрофон ещё 400 мс
                open = hangover > 0;
                if (hangover > 0) --hangover;
            }
            if (muted || deaf) open = false;

            if (open) {
                if (!talking && !previous.empty()) sendFrame(previous);  // не обрезаем начало слова
                sendFrame(frame);
            }
            talking = open;
            previous = std::move(frame);
        }
    }

    // вызывается из аудиопотока, когда динамикам нужен звук
    void onSpeaker(int16_t* out, size_t count) {
        std::vector<int32_t> mix(count, 0);
        {
            std::lock_guard<std::mutex> g(lock);
            for (auto& [id, p] : peers) {
                while (p.pcm.size() < count && p.pull()) {}
                size_t n = std::min(count, p.pcm.size());
                for (size_t i = 0; i < n; ++i) mix[i] += p.pcm[i];
                p.pcm.erase(p.pcm.begin(), p.pcm.begin() + n);
            }
        }
        int vol = deaf ? 0 : volume.load();
        for (size_t i = 0; i < count; ++i)
            out[i] = (int16_t)std::clamp(mix[i] * vol / 100, -32768, 32767);
    }

    void handle(const uint8_t* buf, int n) {
        Header h;
        if (n < (int)sizeof h) return;
        memcpy(&h, buf, sizeof h);
        if (h.magic != MAGIC || h.version != VERSION) return;
        const uint8_t* body = buf + sizeof h;
        size_t len = n - sizeof h;

        if (h.type == PKT_AUDIO && len > 0) {
            std::lock_guard<std::mutex> g(lock);
            if (!peers.count(h.id) && peers.size() >= MAX_CLIENTS) return;
            Peer& p = peers[h.id];
            p.lastAudio = nowMs();
            if (!p.buffering && h.seq < p.next) return;          // опоздавший пакет
            p.jitter[h.seq].assign(body, body + len);
            if (p.jitter.size() > 50) p.jitter.erase(p.jitter.begin());
        } else if (h.type == PKT_ROSTER && len >= 5) {
            uint32_t me;
            memcpy(&me, body, 4);
            myId = me;
            lastRoster = nowMs();
            full = false;
            std::lock_guard<std::mutex> g(lock);
            std::vector<uint32_t> present;
            size_t pos = 5;
            for (int i = 0; i < body[4] && pos + 6 <= len; ++i) {
                uint32_t id;
                memcpy(&id, body + pos, 4);
                uint8_t flags = body[pos + 4], nl = body[pos + 5];
                pos += 6;
                if (pos + nl > len) break;
                if (id != me) {
                    Peer& p = peers[id];
                    p.flags = flags;
                    p.nick = cleanNick((const char*)body + pos, nl);
                    present.push_back(id);
                }
                pos += nl;
            }
            for (auto it = peers.begin(); it != peers.end();)
                it = std::find(present.begin(), present.end(), it->first) == present.end()
                         ? peers.erase(it) : std::next(it);
        } else if (h.type == PKT_FULL) {
            full = true;
        }
    }

    void loop() {
        uint8_t buf[MAX_PACKET];
        uint64_t lastJoin = 0;
        while (running) {
            if (nowMs() - lastJoin >= 1000) { sendJoin(); lastJoin = nowMs(); }  // заодно keepalive
            int n = recv(sock, (char*)buf, sizeof buf, 0);
            if (n > 0) handle(buf, n);
            else if (n < 0 && WSAGetLastError() != WSAETIMEDOUT) Sleep(50);
        }
    }

    static void captureCb(ma_device* d, void*, const void* in, ma_uint32 n) {
        ((Client*)d->pUserData)->onMic((const int16_t*)in, n);
    }
    static void playbackCb(ma_device* d, void* out, const void*, ma_uint32 n) {
        ((Client*)d->pUserData)->onSpeaker((int16_t*)out, n);
    }

    bool openDevice(ma_device& dev, ma_device_type type) {
        ma_device_config c = ma_device_config_init(type);
        c.capture.format = c.playback.format = ma_format_s16;
        c.capture.channels = c.playback.channels = 1;
        c.sampleRate = RATE;
        c.periodSizeInMilliseconds = 20;
        c.dataCallback = type == ma_device_type_capture ? captureCb : playbackCb;
        c.pUserData = this;
        ma_backend backends[] = {ma_backend_wasapi, ma_backend_dsound, ma_backend_winmm
#ifdef TEST_BUILD
            , ma_backend_null
#endif
        };
        if (ma_device_init_ex(backends, sizeof backends / sizeof *backends, nullptr, &c, &dev) != MA_SUCCESS)
            return false;
        if (ma_device_start(&dev) != MA_SUCCESS) { ma_device_uninit(&dev); return false; }
        return true;
    }

    void start() {
        int e;
        enc = opus_encoder_create(RATE, 1, OPUS_APPLICATION_VOIP, &e);
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(40000));
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(10));
        running = true;
        thread = std::thread(&Client::loop, this);
        hasPlayback = openDevice(playback, ma_device_type_playback);
        hasCapture = openDevice(capture, ma_device_type_capture);
    }

    void stop() {
        if (hasCapture) ma_device_uninit(&capture);
        if (hasPlayback) ma_device_uninit(&playback);
        sendRaw(makePacket(PKT_LEAVE, 0, 0));
        running = false;
        if (thread.joinable()) thread.join();
        closesocket(sock);
        opus_encoder_destroy(enc);
    }
};

// ---------------------------------------------------------------- интерфейс
static std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static std::string ask(const char* prompt) {
    printf("%s", prompt);
    fflush(stdout);
    wchar_t buf[256];
    DWORD n = 0;
    if (!ReadConsoleW(GetStdHandle(STD_INPUT_HANDLE), buf, 255, &n, nullptr)) return "";
    std::wstring w(buf, n);
    while (!w.empty() && (w.back() == L'\n' || w.back() == L'\r' || w.back() == L' ')) w.pop_back();
    return toUtf8(w);
}

static std::string myAddresses() {
    char name[256];
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    if (gethostname(name, sizeof name) != 0 || getaddrinfo(name, nullptr, &hints, &res) != 0) return "?";
    std::string out;
    for (addrinfo* a = res; a; a = a->ai_next) {
        std::string ip = inet_ntoa(((sockaddr_in*)a->ai_addr)->sin_addr);
        out += "\n    " + ip + (ip.rfind("26.", 0) == 0 ? "   <- Radmin VPN" : "");
    }
    freeaddrinfo(res);
    return out;
}

static void draw(Client& c, bool host, const std::string& addresses, uint16_t port) {
    std::string s = "\x1b[H";
    auto line = [&](const std::string& t) { s += t + "\x1b[K\n"; };
    if (host) line("Комната создана, друзья найдут её сами. Если нет, твой IP (порт " + std::to_string(port) + "):" + addresses);
    line("");
    if (c.full) line("Комната заполнена.");
    else if (nowMs() - c.lastRoster > 3000) line("Нет связи с комнатой, пробую подключиться...");
    else line("Подключено.");
    line("");

    auto status = [](bool talk, uint8_t f) {
        return std::string(talk ? " (говорит)" : "") + (f & F_DEAF ? " [без звука]" : f & F_MUTED ? " [микрофон выкл]" : "");
    };
    line("  " + c.nick + " (ты)" + status(c.talking, (c.muted ? F_MUTED : 0) | (c.deaf ? F_DEAF : 0)));
    {
        std::lock_guard<std::mutex> g(c.lock);
        for (auto& [id, p] : c.peers) line("  " + p.nick + status(nowMs() - p.lastAudio < 300, p.flags));
    }
    line("");
    if (!c.hasCapture) line("! Микрофон не открылся (проверь устройство и разрешения Windows)");
    if (!c.hasPlayback) line("! Динамики не открылись");

    int bars = std::clamp((c.level + 60) / 2, 0, 30);
    int mark = std::clamp((c.gate + 60) / 2, 0, 29);
    std::string meter(30, '.');
    for (int i = 0; i < bars && i < 30; ++i) meter[i] = '#';
    meter[mark] = '|';
    line("Микрофон [" + meter + "]  порог " + std::to_string(c.gate.load()) + " дБ");
    line(std::string("Режим: ") + (c.ptt ? "рация (держи правый Ctrl)" : "по голосу") +
         "   Громкость: " + std::to_string(c.volume.load()) + "%");
    line("");
    line("M / F8 - микрофон    D / F9 - весь звук    P - режим рации");
    line("+ / -  - порог микрофона    [ / ] - громкость    Q - выход");
    s += "\x1b[J";
    fwrite(s.data(), 1, s.size(), stdout);
    fflush(stdout);
}

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    DWORD mode = 0;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    GetConsoleMode(out, &mode);
    SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    uint16_t port = 45000;
    bool host;
    std::string ip = "127.0.0.1", nick;

#ifdef TEST_BUILD
    if (argc >= 3) {
        host = std::wstring(argv[1]) == L"host";
        nick = toUtf8(argv[2]);
    } else
#endif
    {
        printf("=== Голосовой чат ===\n\n");
        nick = ask("Твой ник: ");
        for (;;) {
            printf("\nИщу комнаты в сети...\n");
            auto rooms = findRooms(port);
            if (rooms.empty()) printf("Комнат не найдено.\n\n");
            for (size_t i = 0; i < rooms.size(); ++i)
                printf("  %zu - комната %s (%s), людей: %d\n", i + 1, rooms[i].name.c_str(),
                       rooms[i].ip.c_str(), rooms[i].people);
            printf("\n%s\nC - создать комнату    R - искать снова    или впиши IP вручную\n",
                   rooms.empty() ? "Enter - создать комнату" : "Enter - зайти в первую");
            std::string c = ask("> ");
            if (c == "r" || c == "R" || c == "к" || c == "К") continue;
            if (c == "c" || c == "C" || c == "с" || c == "С" || (c.empty() && rooms.empty())) {
                host = true;
                break;
            }
            host = false;
            if (c.empty()) ip = rooms[0].ip;
            else if (c.find('.') != std::string::npos) ip = c;
            else {
                int i = atoi(c.c_str());
                if (i < 1 || i > (int)rooms.size()) continue;
                ip = rooms[i - 1].ip;
            }
            break;
        }
    }
#ifdef TEST_BUILD
    if (!host)
        for (auto& r : findRooms(port))
            printf("found: %s %s people=%d\n", r.name.c_str(), r.ip.c_str(), r.people);
#endif
    (void)argc; (void)argv;
    nick = cleanNick(nick.data(), nick.size());

    Server server;
    server.name = nick;
    if (host && !server.start(port)) {
        ask("Не удалось открыть порт 45000 (комната уже запущена?). Enter - выход");
        return 1;
    }
    Client client;
    client.nick = nick;
    if (!client.connectTo(ip, port)) {
        ask("Неверный адрес. Enter - выход");
        server.stop();
        return 1;
    }
    client.start();

#ifdef TEST_BUILD
    // проверка: хост шлёт тон, второй участник считает, сколько громкости до него дошло
    double phase = 0, best = 0;
    for (int i = 0; i < 200; ++i) {
        if (host) {
            std::vector<int16_t> tone(FRAME);
            for (auto& v : tone) v = (int16_t)(8000 * sin(phase += 2 * 3.14159265 * 440 / RATE));
            client.sendFrame(tone);
        } else {
            std::vector<int16_t> o(FRAME);
            client.onSpeaker(o.data(), FRAME);
            double sum = 0;
            for (int16_t v : o) sum += (double)v * v;
            best = std::max(best, sqrt(sum / FRAME));
        }
        Sleep(20);
    }
    {
        std::lock_guard<std::mutex> g(client.lock);
        printf("%s: id=%u peers=%zu rms=%.0f\n", nick.c_str(), client.myId.load(), client.peers.size(), best);
        for (auto& [id, p] : client.peers) printf("  peer %u %s\n", id, p.nick.c_str());
    }
#else
    std::string addresses = host ? myAddresses() : "";
    printf("\x1b[2J");
    bool quit = false, f8 = false, f9 = false;
    uint64_t lastDraw = 0;
    while (!quit) {
        bool changed = false;
        while (_kbhit()) {
            int k = _getwch();
            // учитываем и русскую раскладку
            if (k == 'm' || k == 'M' || k == L'ь' || k == L'Ь') client.muted = !client.muted, changed = true;
            else if (k == 'd' || k == 'D' || k == L'в' || k == L'В') client.deaf = !client.deaf, changed = true;
            else if (k == 'p' || k == 'P' || k == L'з' || k == L'З') client.ptt = !client.ptt;
            else if (k == '+' || k == '=') client.gate = std::min(client.gate + 3, -3);
            else if (k == '-') client.gate = std::max(client.gate - 3, -60);
            else if (k == ']' || k == L'ъ') client.volume = std::min(client.volume + 10, 300);
            else if (k == '[' || k == L'х') client.volume = std::max(client.volume - 10, 0);
            else if (k == 'q' || k == 'Q' || k == L'й' || k == L'Й') quit = true;
        }
        // F8/F9 работают и когда окно свёрнуто (например, в игре)
        bool n8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0, n9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        if (n8 && !f8) client.muted = !client.muted, changed = true;
        if (n9 && !f9) client.deaf = !client.deaf, changed = true;
        f8 = n8; f9 = n9;
        if (changed) client.sendJoin();
        if (nowMs() - lastDraw >= 100) { draw(client, host, addresses, port); lastDraw = nowMs(); }
        Sleep(20);
    }
#endif
    client.stop();
    server.stop();
    WSACleanup();
    return 0;
}
