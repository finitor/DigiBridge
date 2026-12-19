#include "sdkconfig.h"

#if CONFIG_DIGIBRIDGE_ICOM_LAN

#include "icom_lan.h"
#include "audio_capture.h"
#include "ft991a_cat.h"
#include "g90_civ.h"
#include "tci_rx.h"

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace {

constexpr char TAG[] = "icom_lan";

constexpr uint16_t kCtrlPort = 50001;
constexpr uint16_t kCivPort = 50002;
constexpr uint16_t kAudioPort = 50003;

// Advertise as IC-705 (0xA4): HF + 6m + 2m + 70cm, 2 antennas, DATA switch 1A 06.
constexpr uint8_t kCivAddress = 0xA4;
constexpr char kRadioName[] = "DigiBridge";

constexpr char kNvsNs[] = "icom_lan";
constexpr char kNvsUserKey[] = "user";
constexpr char kNvsPassKey[] = "pass";
constexpr char kDefaultUser[] = "digibridge";
constexpr char kDefaultPass[] = "digibridge";

constexpr size_t kHeaderSize = 0x10;
constexpr size_t kControlSize = 0x10;
constexpr size_t kPingSize = 0x15;
constexpr size_t kOpenCloseSize = 0x16;
constexpr size_t kTokenSize = 0x40;
constexpr size_t kStatusSize = 0x50;
constexpr size_t kLoginRespSize = 0x60;
constexpr size_t kLoginSize = 0x80;
constexpr size_t kConnInfoSize = 0x90;
constexpr size_t kCapabilitiesSize = 0x42;
constexpr size_t kRadioCapSize = 0x66;
constexpr size_t kCivHeaderSize = 0x15;
constexpr size_t kAudioHeaderSize = 0x18;

constexpr uint16_t kCtrlIdle = 0x00;
constexpr uint16_t kCtrlRetransmit = 0x01;
constexpr uint16_t kCtrlAreYouThere = 0x03;
constexpr uint16_t kCtrlIAmHere = 0x04;
constexpr uint16_t kCtrlDisconnect = 0x05;
constexpr uint16_t kCtrlReady = 0x06;
constexpr uint16_t kCtrlPing = 0x07;

constexpr uint32_t kBadCredentials = 0xFEFFFFFFu;
constexpr uint16_t kCapMac = 0x0101u;

constexpr int64_t kStaleTimeoutUs = 15000000LL;
constexpr int64_t kTxAudioTimeoutUs = 1500000LL;

// Icom's 159-byte credential obfuscation table (matches sdroxide-icomnet::protocol::passcode).
constexpr uint8_t kPasscodeTable[159] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x47, 0x5d, 0x4c, 0x42, 0x66, 0x20, 0x23, 0x46, 0x4e, 0x57, 0x45, 0x3d, 0x67,
    0x76, 0x60, 0x41, 0x62, 0x39, 0x59, 0x2d, 0x68, 0x7e, 0x7c, 0x65, 0x7d, 0x49, 0x29, 0x72,
    0x73, 0x78, 0x21, 0x6e, 0x5a, 0x5e, 0x4a, 0x3e, 0x71, 0x2c, 0x2a, 0x54, 0x3c, 0x3a, 0x63,
    0x4f, 0x43, 0x75, 0x27, 0x79, 0x5b, 0x35, 0x70, 0x48, 0x6b, 0x56, 0x6f, 0x34, 0x32, 0x6c,
    0x30, 0x61, 0x6d, 0x7b, 0x2f, 0x4b, 0x64, 0x38, 0x2b, 0x2e, 0x50, 0x40, 0x3f, 0x55, 0x33,
    0x37, 0x25, 0x77, 0x24, 0x26, 0x74, 0x6a, 0x28, 0x53, 0x4d, 0x69, 0x22, 0x5c, 0x44, 0x31,
    0x36, 0x58, 0x3b, 0x7a, 0x51, 0x5f, 0x52, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

inline void put_u16_le(uint8_t *b, size_t at, uint16_t v) {
    b[at] = static_cast<uint8_t>(v & 0xFF);
    b[at + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}
inline void put_u32_le(uint8_t *b, size_t at, uint32_t v) {
    b[at] = static_cast<uint8_t>(v & 0xFF);
    b[at + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    b[at + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    b[at + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}
inline void put_u16_be(uint8_t *b, size_t at, uint16_t v) {
    b[at] = static_cast<uint8_t>((v >> 8) & 0xFF);
    b[at + 1] = static_cast<uint8_t>(v & 0xFF);
}
inline void put_u32_be(uint8_t *b, size_t at, uint32_t v) {
    b[at] = static_cast<uint8_t>((v >> 24) & 0xFF);
    b[at + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    b[at + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    b[at + 3] = static_cast<uint8_t>(v & 0xFF);
}
inline uint16_t get_u16_le(const uint8_t *b, size_t at) {
    return static_cast<uint16_t>(b[at] | (static_cast<uint16_t>(b[at + 1]) << 8));
}
inline uint32_t get_u32_le(const uint8_t *b, size_t at) {
    return static_cast<uint32_t>(b[at]) |
           (static_cast<uint32_t>(b[at + 1]) << 8) |
           (static_cast<uint32_t>(b[at + 2]) << 16) |
           (static_cast<uint32_t>(b[at + 3]) << 24);
}

void encode_passcode(const char *s, uint8_t out[16]) {
    std::memset(out, 0, 16);
    if (!s) return;
    const size_t n = std::strlen(s);
    for (size_t i = 0; i < n && i < 16; ++i) {
        size_t p = static_cast<uint8_t>(s[i]) + i;
        if (p > 126) {
            p = 32 + (p % 127);
        }
        out[i] = kPasscodeTable[p];
    }
}

uint32_t make_session_id(uint32_t ipv4_host_order, uint16_t port) {
    const uint32_t o2 = (ipv4_host_order >> 8) & 0xFFu;
    const uint32_t o3 = ipv4_host_order & 0xFFu;
    return (o2 << 24) | (o3 << 16) | static_cast<uint32_t>(port);
}

// Tracked retransmit ring for one UDP stream (allocated in PSRAM when available).
struct RetxSlot {
    uint16_t seq;
    uint16_t len;
    uint8_t data[1024];
};

struct UdpStream {
    int sock = -1;
    uint16_t local_port = 0;
    uint32_t my_id = 0;
    uint32_t peer_id = 0;
    sockaddr_in peer = {};
    bool has_peer = false;
    uint16_t send_seq = 0;
    uint16_t inner_seq = 0;
    int64_t last_rx_us = 0;

    RetxSlot *retx = nullptr;
    size_t retx_cap = 0;
    size_t retx_head = 0;

    void reset_session(uint32_t ipv4_host_order) {
        my_id = make_session_id(ipv4_host_order, local_port);
        peer_id = 0;
        has_peer = false;
        send_seq = 0;
        inner_seq = 0;
        last_rx_us = 0;
        retx_head = 0;
        if (retx) {
            for (size_t i = 0; i < retx_cap; ++i) {
                retx[i].len = 0;
            }
        }
    }

    void write_raw(const uint8_t *buf, size_t len) const {
        if (sock >= 0 && has_peer) {
            (void)sendto(sock, buf, len, 0, reinterpret_cast<const sockaddr *>(&peer), sizeof(peer));
        }
    }

    void send_control(uint16_t kind, uint16_t seq = 0) const {
        uint8_t p[kControlSize] = {};
        put_u32_le(p, 0, kControlSize);
        put_u16_le(p, 4, kind);
        put_u16_le(p, 6, seq);
        put_u32_le(p, 8, my_id);
        put_u32_le(p, 12, peer_id);
        write_raw(p, sizeof(p));
    }

    void send_tracked(uint8_t *buf, size_t len) {
        put_u32_le(buf, 0, static_cast<uint32_t>(len));
        put_u16_le(buf, 4, 0);
        put_u16_le(buf, 6, send_seq);
        put_u32_le(buf, 8, my_id);
        put_u32_le(buf, 12, peer_id);
        write_raw(buf, len);
        if (retx && retx_cap > 0 && len <= sizeof(RetxSlot::data)) {
            RetxSlot &slot = retx[retx_head];
            slot.seq = send_seq;
            slot.len = static_cast<uint16_t>(len);
            std::memcpy(slot.data, buf, len);
            retx_head = (retx_head + 1) % retx_cap;
        }
        ++send_seq;
    }

    void serve_retransmit(const uint8_t *pkt, size_t n) const {
        if (!retx || retx_cap == 0) return;
        auto resend_one = [&](uint16_t seq) {
            for (size_t i = 0; i < retx_cap; ++i) {
                if (retx[i].len > 0 && retx[i].seq == seq) {
                    write_raw(retx[i].data, retx[i].len);
                    break;
                }
            }
        };
        if (n == kControlSize) {
            resend_one(get_u16_le(pkt, 6));
            return;
        }
        for (size_t at = kHeaderSize; at + 4 <= n; at += 4) {
            const uint16_t first = get_u16_le(pkt, at);
            const uint16_t last = get_u16_le(pkt, at + 2);
            uint16_t span = static_cast<uint16_t>(last - first);
            if (span > 32) span = 32;
            for (uint16_t i = 0; i <= span; ++i) {
                resend_one(static_cast<uint16_t>(first + i));
            }
        }
    }
};

// SPSC PSRAM ring for RX 16-bit mono PCM (20 ms = 1920 bytes per slot)
struct RxPcmSlot {
    size_t length;
    uint8_t pcm[1920];
};
constexpr size_t kRxRingSlots = 65;  // 64 usable slots (1280 ms)
RxPcmSlot *rx_ring = nullptr;
std::atomic<size_t> rx_ring_head{0};
std::atomic<size_t> rx_ring_tail{0};

// Credentials & state
portMUX_TYPE cred_mux = portMUX_INITIALIZER_UNLOCKED;
char icom_user[24] = {};
char icom_pass[24] = {};

std::atomic<bool> net_up{false};
std::atomic<bool> icom_enabled{true};
std::atomic<uint32_t> local_ipv4{0};
std::atomic<bool> client_connected{false};
std::atomic<bool> audio_streaming{false};
std::atomic<bool> icom_ptt_requested{false};
std::atomic<uint32_t> icom_tx_gen{1000};  // disjoint range from TCI tx_generation
std::atomic<int64_t> last_tx_audio_us{0};

// Cached K3 radio state (updated from main.cpp on_serial_data)
struct K3State {
    std::atomic<uint64_t> freq_hz{0};
    std::atomic<uint8_t> mode{2};       // K3 MD: 1=LSB, 2=USB, 3=CW, 4=FM, 5=AM, 6=DATA, 7=CW-R, 9=DATA-R
    std::atomic<uint8_t> data_sub{0};   // K3 DT: 0=DATA A
    std::atomic<bool> tx_on{false};
    std::atomic<uint8_t> squelch{0};    // 0..255
    std::atomic<uint8_t> rf_gain{250};  // 0..255
    std::atomic<uint8_t> rf_power{10};  // 0..100 W
    std::atomic<uint8_t> smeter{0};     // 0..15 (K30) or 0..21 (K31)
    std::atomic<uint8_t> preamp{0};     // 0/1
    std::atomic<uint8_t> atten{0};      // 0/1
    std::atomic<uint8_t> antenna{1};    // 1/2
    std::atomic<uint8_t> rx_ant{0};     // 0/1 (K3 AR0/AR1)
    std::atomic<uint8_t> split{0};      // 0/1 (K3 FT0/FT1)
    // G90 profile: CI-V-native meter values, served without K3 scaling.
    std::atomic<uint16_t> smeter_civ{0};  // 0..241 Icom scale
    std::atomic<uint16_t> power_civ{0};   // 0..255 raw 0x14 0A value
};
K3State k3;

// Peer IP string for status display
portMUX_TYPE peer_mux = portMUX_INITIALIZER_UNLOCKED;
char peer_str[32] = "none";

void set_peer_str(const sockaddr_in *addr) {
    char tmp[32] = "none";
    if (addr) {
        char ip[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip))) {
            std::snprintf(tmp, sizeof(tmp), "%s:%u", ip, static_cast<unsigned>(ntohs(addr->sin_port)));
        }
    }
    portENTER_CRITICAL(&peer_mux);
    std::snprintf(peer_str, sizeof(peer_str), "%s", tmp);
    portEXIT_CRITICAL(&peer_mux);
}

void load_credentials() {
    char u[sizeof(icom_user)] = {};
    char p[sizeof(icom_pass)] = {};
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READONLY, &h) == ESP_OK) {
        size_t ulen = sizeof(u);
        size_t plen = sizeof(p);
        if (nvs_get_str(h, kNvsUserKey, u, &ulen) != ESP_OK) u[0] = '\0';
        if (nvs_get_str(h, kNvsPassKey, p, &plen) != ESP_OK) p[0] = '\0';
        nvs_close(h);
    }
    if (!u[0] || !p[0]) {
        std::snprintf(u, sizeof(u), "%s", kDefaultUser);
        std::snprintf(p, sizeof(p), "%s", kDefaultPass);
    }
    portENTER_CRITICAL(&cred_mux);
    std::snprintf(icom_user, sizeof(icom_user), "%s", u);
    std::snprintf(icom_pass, sizeof(icom_pass), "%s", p);
    portEXIT_CRITICAL(&cred_mux);
}

int open_udp_port(uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// ---- BCD & CI-V <-> K3 helpers ----

size_t encode_bcd_freq(uint64_t hz, uint8_t out[6]) {
    // Standard 5-byte CI-V BCD up to 9.999 GHz; 6-byte (IC-905 / modified IC-705) for >= 10 GHz.
    const size_t nbytes = (hz >= 10000000000ULL) ? 6 : 5;
    uint64_t v = hz;
    for (size_t i = 0; i < nbytes; ++i) {
        const uint8_t lo = static_cast<uint8_t>(v % 10);
        v /= 10;
        const uint8_t hi = static_cast<uint8_t>(v % 10);
        v /= 10;
        out[i] = static_cast<uint8_t>(lo | (hi << 4));
    }
    return nbytes;
}

bool decode_bcd_freq(const uint8_t *b, size_t len, uint64_t &hz_out) {
    if (len < 5) return false;
    const size_t nbytes = (len >= 6) ? 6 : 5;
    uint64_t hz = 0;
    for (size_t i = nbytes; i-- > 0;) {
        const uint8_t hi = (b[i] >> 4) & 0x0F;
        const uint8_t lo = b[i] & 0x0F;
        if (hi > 9 || lo > 9) return false;
        hz = hz * 100 + hi * 10 + lo;
    }
    if (hz == 0) return false;
    hz_out = hz;
    return true;
}

void encode_bcd_255(uint16_t val, uint8_t out[2]) {
    if (val > 255) val = 255;
    const uint8_t hundreds = static_cast<uint8_t>(val / 100);
    const uint8_t tens = static_cast<uint8_t>((val / 10) % 10);
    const uint8_t ones = static_cast<uint8_t>(val % 10);
    out[0] = hundreds;
    out[1] = static_cast<uint8_t>((tens << 4) | ones);
}

bool decode_bcd_255(const uint8_t *b, uint16_t &val_out) {
    const uint8_t h = b[0] & 0x0F;
    const uint8_t t = (b[1] >> 4) & 0x0F;
    const uint8_t o = b[1] & 0x0F;
    if (h > 9 || t > 9 || o > 9) return false;
    uint16_t v = static_cast<uint16_t>(h * 100 + t * 10 + o);
    if (v > 255) v = 255;
    val_out = v;
    return true;
}

uint8_t k3_mode_to_civ(uint8_t md) {
    switch (md) {
        case 1: return 0x00;  // LSB
        case 2: return 0x01;  // USB
        case 3: return 0x03;  // CW
        case 4: return 0x05;  // FM
        case 5: return 0x02;  // AM
        case 6: return 0x01;  // DATA (USB-D)
        case 7: return 0x07;  // CW-R
        case 9: return 0x00;  // DATA-R (LSB-D)
        default: return 0x01;
    }
}

uint8_t civ_mode_to_k3(uint8_t civ_mode, bool data_on) {
    if (data_on) {
        return (civ_mode == 0x00) ? 9 : 6;
    }
    switch (civ_mode) {
        case 0x00: return 1;  // LSB
        case 0x01: return 2;  // USB
        case 0x02: return 5;  // AM
        case 0x03: return 3;  // CW
        case 0x04: return 6;  // RTTY -> DATA
        case 0x05: return 4;  // FM
        case 0x07: return 7;  // CW-R
        case 0x08: return 9;  // RTTY-R -> DATA-R
        default: return 2;
    }
}

void send_civ_frame(UdpStream &civ, const uint8_t *frame, size_t frame_len) {
    if (!civ.has_peer || frame_len == 0 || kCivHeaderSize + frame_len > 256) return;
    uint8_t pkt[256] = {};
    pkt[0x10] = 0xC1;
    put_u16_le(pkt, 0x11, static_cast<uint16_t>(frame_len));
    put_u16_be(pkt, 0x13, civ.inner_seq++);
    std::memcpy(pkt + kCivHeaderSize, frame, frame_len);
    civ.send_tracked(pkt, kCivHeaderSize + frame_len);
}

void send_civ_ack(UdpStream &civ, bool ok = true) {
    const uint8_t ack[6] = {0xFE, 0xFE, 0xE0, kCivAddress, static_cast<uint8_t>(ok ? 0xFB : 0xFA), 0xFD};
    send_civ_frame(civ, ack, sizeof(ack));
}

void send_civ_reply(UdpStream &civ, const uint8_t *body, size_t body_len) {
    if (body_len + 5 > 64) return;
    uint8_t f[64];
    f[0] = 0xFE;
    f[1] = 0xFE;
    f[2] = 0xE0;
    f[3] = kCivAddress;
    std::memcpy(f + 4, body, body_len);
    f[4 + body_len] = 0xFD;
    send_civ_frame(civ, f, 5 + body_len);
}

void handle_civ_frame(UdpStream &civ, const uint8_t *frame, size_t len) {
    // FE FE <to> <from> <cmd> ... FD
    if (len < 6 || frame[0] != 0xFE || frame[1] != 0xFE || frame[len - 1] != 0xFD) {
        return;
    }
    const uint8_t cmd = frame[4];
    const size_t payload_len = len - 6;  // bytes between cmd and FD
    const uint8_t *payload = frame + 5;
    const bool is_g90 = digibridge_rig_type() == RigType::G90;

    if (is_g90) {
        // G90 profile: the radio speaks CI-V natively. Forward supported
        // writes with the address rewritten 0xA4 -> 0x70; reads are served
        // from cache below; PTT goes through modem-line RTS, not CI-V.
        auto forward = [&]() {
            uint8_t f[g90::kMaxFrame];
            if (len > sizeof(f)) return;
            std::memcpy(f, frame, len);
            f[2] = g90::kAddress;
            f[3] = g90::kController;
            cat_queue_civ(f, len);
        };
        switch (cmd) {
            case 0x05: {  // Set frequency
                uint64_t hz = 0;
                if (decode_bcd_freq(payload, payload_len, hz)) {
                    forward();
                    k3.freq_hz.store(hz);
                    send_civ_ack(civ, true);
                } else {
                    send_civ_ack(civ, false);
                }
                return;
            }
            case 0x06:  // Set mode
                if (payload_len >= 1) {
                    forward();
                    k3.mode.store(civ_mode_to_k3(payload[0], false));
                    send_civ_ack(civ, true);
                }
                return;
            case 0x26:  // Set mode/data/filter (write form has 3 payload bytes)
                if (payload_len >= 4 && payload[0] == 0x00) {
                    forward();
                    k3.mode.store(civ_mode_to_k3(payload[1], payload[2] != 0));
                    send_civ_ack(civ, true);
                    return;
                }
                break;  // read form: fall through to cache reply below
            case 0x1A:  // DATA switch -> 0x26 write on the G90
                if (payload_len >= 1 && payload[0] == 0x06) {
                    if (payload_len == 1) {
                        const uint8_t md = k3.mode.load();
                        const uint8_t body[4] = {0x1A, 0x06,
                            static_cast<uint8_t>((md == 6 || md == 9) ? 1 : 0), 0x01};
                        send_civ_reply(civ, body, sizeof(body));
                    } else {
                        const bool want_data = payload[1] != 0;
                        const uint8_t cur = k3.mode.load();
                        const uint8_t base = (cur == 1 || cur == 9) ? 0x00 : 0x01;
                        const uint8_t body[] = {0x26, 0x00, base,
                            static_cast<uint8_t>(want_data ? 1 : 0), 0x01};
                        uint8_t f[g90::kMaxFrame];
                        const size_t flen = g90::build_frame(body, sizeof(body), f, sizeof(f));
                        if (flen) cat_queue_civ(f, flen);
                        k3.mode.store(civ_mode_to_k3(base, want_data));
                        send_civ_ack(civ, true);
                    }
                    return;
                }
                break;
            case 0x0F:  // Split set
                if (payload_len >= 1 && (payload[0] == 0x00 || payload[0] == 0x01)) {
                    forward();
                    k3.split.store(payload[0]);
                    send_civ_ack(civ, true);
                    return;
                }
                break;
            case 0x14:  // RF power set forwards; other levels are cache-only
                if (payload_len >= 3 && payload[0] == 0x0A) {
                    forward();
                    uint16_t v = 0;
                    if (decode_bcd_255(payload + 1, v)) k3.power_civ.store(v);
                    send_civ_ack(civ, true);
                    return;
                }
                break;
            case 0x1C:  // PTT via RTS
                if (payload_len >= 2 && payload[0] == 0x00) {
                    if (payload[1] != 0) {
                        icom_tx_gen.fetch_add(1);
                        last_tx_audio_us.store(esp_timer_get_time());
                        icom_ptt_requested.store(true);
                        cat_queue_ptt(true);
                        ESP_LOGW(TAG, "Icom LAN requested G90 PTT ON (RTS)");
                    } else {
                        icom_lan_stop_tx();
                    }
                    send_civ_ack(civ, true);
                    return;
                }
                break;
            default:
                break;
        }
    }

    switch (cmd) {
        case 0x03: {  // Read frequency
            uint8_t body[7];
            body[0] = 0x03;
            const size_t nbytes = encode_bcd_freq(k3.freq_hz.load(), body + 1);
            send_civ_reply(civ, body, 1 + nbytes);
            break;
        }
        case 0x05: {  // Set frequency
            uint64_t hz = 0;
            if (decode_bcd_freq(payload, payload_len, hz)) {
                if (hz != k3.freq_hz.load()) {
                    char cat[32];
                    std::snprintf(cat, sizeof(cat), "FA%011" PRIu64 ";FA;", hz);
                    cat_queue_raw(cat);
                    k3.freq_hz.store(hz);
                }
                send_civ_ack(civ, true);
            } else {
                send_civ_ack(civ, false);
            }
            break;
        }
        case 0x04: {  // Read mode
            const uint8_t body[3] = {0x04, k3_mode_to_civ(k3.mode.load()), 0x01};
            send_civ_reply(civ, body, sizeof(body));
            break;
        }
        case 0x06: {  // Set mode
            if (payload_len >= 1) {
                const uint8_t md = civ_mode_to_k3(payload[0], false);
                if (md != k3.mode.load()) {
                    char cat[24];
                    std::snprintf(cat, sizeof(cat), "MD%u;MD;DT;", static_cast<unsigned>(md));
                    cat_queue_raw(cat);
                    k3.mode.store(md);
                }
                send_civ_ack(civ, true);
            }
            break;
        }
        case 0x1A: {
            if (payload_len >= 1 && payload[0] == 0x06) {
                // DATA mode switch
                if (payload_len == 1) {
                    const uint8_t md = k3.mode.load();
                    const uint8_t is_data = (md == 6 || md == 9) ? 1 : 0;
                    const uint8_t body[4] = {0x1A, 0x06, is_data, 0x01};
                    send_civ_reply(civ, body, sizeof(body));
                } else {
                    const bool want_data = payload[1] != 0;
                    const uint8_t cur = k3.mode.load();
                    const uint8_t target = want_data
                        ? ((cur == 1 || cur == 9) ? 9 : 6)
                        : ((cur == 9) ? 1 : (cur == 6 ? 2 : cur));
                    if (target != cur || (want_data && k3.data_sub.load() != 0)) {
                        char cat[24];
                        std::snprintf(cat, sizeof(cat), "MD%u;%sMD;DT;",
                                      static_cast<unsigned>(target),
                                      (target == 6 || target == 9) ? "DT0;" : "");
                        cat_queue_raw(cat);
                        k3.mode.store(target);
                    }
                    send_civ_ack(civ, true);
                }
            } else if (payload_len >= 3 && payload[0] == 0x05) {
                // Set-mode menu read/write (e.g., LAN mod input) — acknowledge cleanly
                if (payload_len == 3) {
                    const uint8_t body[5] = {0x1A, 0x05, payload[1], payload[2], 0x00};
                    send_civ_reply(civ, body, sizeof(body));
                } else {
                    send_civ_ack(civ, true);
                }
            } else {
                send_civ_ack(civ, true);
            }
            break;
        }
        case 0x1C: {  // PTT
            if (payload_len >= 1 && payload[0] == 0x00) {
                if (payload_len == 1) {
                    const uint8_t body[3] = {0x1C, 0x00, static_cast<uint8_t>(k3.tx_on.load() ? 1 : 0)};
                    send_civ_reply(civ, body, sizeof(body));
                } else {
                    const bool on = payload[1] != 0;
                    if (on) {
                        icom_tx_gen.fetch_add(1);
                        last_tx_audio_us.store(esp_timer_get_time());
                        icom_ptt_requested.store(true);
                        cat_queue_raw("TX;TQ;");
                        ESP_LOGW(TAG, "Icom LAN requested K3 PTT ON");
                    } else {
                        icom_lan_stop_tx();
                    }
                    send_civ_ack(civ, true);
                }
            }
            break;
        }
        case 0x14: {  // Levels: 0x02 RF gain, 0x03 Squelch, 0x0A RF power
            if (payload_len < 1) break;
            const uint8_t sub = payload[0];
            if (sub == 0x03) {  // Squelch
                if (payload_len == 1) {
                    uint8_t body[4] = {0x14, 0x03, 0, 0};
                    encode_bcd_255(k3.squelch.load(), body + 2);
                    send_civ_reply(civ, body, sizeof(body));
                } else if (payload_len >= 3) {
                    uint16_t v = 0;
                    if (decode_bcd_255(payload + 1, v)) {
                        if (static_cast<uint8_t>(v) != k3.squelch.load()) {
                            char cat[20];
                            std::snprintf(cat, sizeof(cat), "SQ%03u;SQ;", static_cast<unsigned>(v));
                            cat_queue_raw(cat);
                            k3.squelch.store(static_cast<uint8_t>(v));
                        }
                        send_civ_ack(civ, true);
                    }
                }
            } else if (sub == 0x02) {  // RF Gain
                if (payload_len == 1) {
                    uint8_t body[4] = {0x14, 0x02, 0, 0};
                    encode_bcd_255(k3.rf_gain.load(), body + 2);
                    send_civ_reply(civ, body, sizeof(body));
                } else if (payload_len >= 3) {
                    uint16_t v = 0;
                    if (decode_bcd_255(payload + 1, v)) {
                        if (static_cast<uint8_t>(v) != k3.rf_gain.load()) {
                            char cat[20];
                            std::snprintf(cat, sizeof(cat), "RG%03u;RG;", static_cast<unsigned>(v));
                            cat_queue_raw(cat);
                            k3.rf_gain.store(static_cast<uint8_t>(v));
                        }
                        send_civ_ack(civ, true);
                    }
                }
            } else if (sub == 0x0A) {  // RF Power (0..255 <-> K3 0..100 W)
                if (payload_len == 1) {
                    uint8_t body[4] = {0x14, 0x0A, 0, 0};
                    const uint16_t scaled = is_g90 ? k3.power_civ.load()
                        : static_cast<uint16_t>((k3.rf_power.load() * 255u) / 100u);
                    encode_bcd_255(scaled, body + 2);
                    send_civ_reply(civ, body, sizeof(body));
                } else if (payload_len >= 3) {
                    uint16_t v = 0;
                    if (decode_bcd_255(payload + 1, v)) {
                        const unsigned watts = (v * 100u + 127u) / 255u;
                        if (static_cast<uint8_t>(watts) != k3.rf_power.load()) {
                            char cat[20];
                            std::snprintf(cat, sizeof(cat), "PC%03u;PC;", watts);
                            cat_queue_raw(cat);
                            k3.rf_power.store(static_cast<uint8_t>(watts));
                        }
                        send_civ_ack(civ, true);
                    }
                }
            } else {
                send_civ_ack(civ, true);
            }
            break;
        }
        case 0x15: {  // Meters
            if (payload_len < 1) break;
            uint8_t body[4] = {0x15, payload[0], 0, 0};
            if (payload[0] == 0x02) {
                // K3 basic SM (K30): 0..6 = S0..S9, 6..15 = S9..S9+60.
                // Icom CI-V 0x15 02: 0..120 = S0..S9, 120..241 = S9..S9+60.
                // G90 already reports on the Icom scale; serve it raw.
                const uint16_t sm = k3.smeter.load();
                uint16_t icom_s = 0;
                if (is_g90) {
                    icom_s = k3.smeter_civ.load();
                } else if (sm <= 6) {
                    icom_s = static_cast<uint16_t>(sm * 20u);
                } else {
                    const uint16_t above = (sm > 15) ? 9u : static_cast<uint16_t>(sm - 6u);
                    icom_s = static_cast<uint16_t>(120u + (above * 121u) / 9u);
                }
                encode_bcd_255(icom_s, body + 2);
                send_civ_reply(civ, body, sizeof(body));
            } else if (payload[0] == 0x11 || payload[0] == 0x12 || payload[0] == 0x13) {
                send_civ_reply(civ, body, sizeof(body));
            }
            break;
        }
        case 0x11: {  // Attenuator (0x00=off, >0=on)
            if (payload_len == 0) {
                const uint8_t body[2] = {0x11, static_cast<uint8_t>(k3.atten.load() ? 0x12 : 0x00)};
                send_civ_reply(civ, body, sizeof(body));
            } else {
                const bool on = payload[0] != 0;
                cat_queue_raw(on ? "RA01;RA;" : "RA00;RA;");
                k3.atten.store(on ? 1 : 0);
                send_civ_ack(civ, true);
            }
            break;
        }
        case 0x12: {  // Antenna (0x00=ANT1, 0x01=ANT2) + optional RX ANT byte (0x00=off, 0x01=on)
            if (payload_len == 0) {
                const uint8_t body[3] = {
                    0x12,
                    static_cast<uint8_t>(k3.antenna.load() == 2 ? 0x01 : 0x00),
                    k3.rx_ant.load(),
                };
                send_civ_reply(civ, body, sizeof(body));
            } else {
                const uint8_t ant = (payload[0] == 0x01) ? 2 : 1;
                if (payload_len >= 2) {
                    const uint8_t rx_on = payload[1] != 0 ? 1 : 0;
                    char cat[24];
                    std::snprintf(cat, sizeof(cat), "AN%u;AR%u;AN;AR;",
                                  static_cast<unsigned>(ant), static_cast<unsigned>(rx_on));
                    cat_queue_raw(cat);
                    k3.rx_ant.store(rx_on);
                } else {
                    cat_queue_raw(ant == 2 ? "AN2;AN;" : "AN1;AN;");
                }
                k3.antenna.store(ant);
                send_civ_ack(civ, true);
            }
            break;
        }
        case 0x16: {  // Function switches (0x02 Preamp, etc.)
            if (payload_len >= 1 && payload[0] == 0x02) {
                if (payload_len == 1) {
                    const uint8_t body[3] = {0x16, 0x02, k3.preamp.load()};
                    send_civ_reply(civ, body, sizeof(body));
                } else {
                    const bool on = payload[1] != 0;
                    cat_queue_raw(on ? "PA1;PA;" : "PA0;PA;");
                    k3.preamp.store(on ? 1 : 0);
                    send_civ_ack(civ, true);
                }
            } else {
                send_civ_ack(civ, true);
            }
            break;
        }
        case 0x0F: {  // Split (0x00=OFF, 0x01=ON; 0x10/0x11/0x12=simplex/DUP-/DUP+)
            if (payload_len == 0) {
                const uint8_t body[2] = {0x0F, k3.split.load()};
                send_civ_reply(civ, body, sizeof(body));
            } else if (payload[0] == 0x00 || payload[0] == 0x01) {
                const uint8_t on = payload[0];
                cat_queue_raw(on ? "FT1;FT;" : "FT0;FT;");
                k3.split.store(on);
                send_civ_ack(civ, true);
            } else {
                send_civ_ack(civ, true);
            }
            break;
        }
        case 0x26: {  // Read mode/data/filter
            const uint8_t md = k3.mode.load();
            const uint8_t body[5] = {0x26, 0x00, k3_mode_to_civ(md),
                static_cast<uint8_t>((md == 6 || md == 9) ? 1 : 0), 0x01};
            send_civ_reply(civ, body, sizeof(body));
            break;
        }
        case 0x21:
        case 0x27:
            // Acknowledge RIT/scope commands cleanly (no scope sweeps sent).
            send_civ_ack(civ, true);
            break;
        default:
            break;
    }
}

void build_capabilities(uint8_t *p, size_t &out_len) {
    out_len = kCapabilitiesSize + kRadioCapSize;
    std::memset(p, 0, out_len);
    put_u16_le(p, 0x40, 1);  // 1 radio
    const size_t c = kCapabilitiesSize;
    put_u16_be(p, c + 0x07, kCapMac);
    p[c + 0x0A] = 0x00;
    p[c + 0x0B] = 0x90;
    p[c + 0x0C] = 0xC7;
    p[c + 0x0D] = 0xD1;
    p[c + 0x0E] = 0x6B;
    p[c + 0x0F] = 0x01;
    const size_t nlen = std::strlen(kRadioName);
    std::memcpy(p + c + 0x10, kRadioName, nlen < 32 ? nlen : 32);
    std::memcpy(p + c + 0x30, "ICOM", 4);
    p[c + 0x52] = kCivAddress;
    put_u16_be(p, c + 0x53, 0x000F);  // RX codecs
    put_u16_be(p, c + 0x55, 0x000F);  // TX codecs
    put_u32_le(p, c + 0x5A, 115200);
}

struct IcomServer {
    UdpStream ctrl;
    UdpStream civ;
    UdpStream audio;
    uint32_t token = 0x4B374D44u;
    uint16_t token_request = 0;
    bool civ_open = false;

    uint32_t tx_pkts = 0;
    uint32_t tx_seq_gaps = 0;
    uint32_t tx_enq_drops = 0;
    uint16_t tx_expect_seq = 0;
    bool tx_seq_init = false;

    void reset_all(uint32_t ip) {
        icom_lan_stop_tx();
        client_connected.store(false);
        audio_streaming.store(false);
        civ_open = false;
        tx_pkts = 0;
        tx_seq_gaps = 0;
        tx_enq_drops = 0;
        tx_seq_init = false;
        ctrl.reset_session(ip);
        civ.reset_session(ip);
        audio.reset_session(ip);
        rx_ring_head.store(rx_ring_tail.load(std::memory_order_acquire), std::memory_order_release);
        set_peer_str(nullptr);
    }

    bool poll_stream(UdpStream &st, uint8_t *buf, size_t buf_cap, size_t &out_len, bool &disconnected) {
        sockaddr_in from = {};
        socklen_t from_len = sizeof(from);
        const ssize_t n = recvfrom(st.sock, buf, buf_cap, 0, reinterpret_cast<sockaddr *>(&from), &from_len);
        if (n <= 0) return false;
        const size_t len = static_cast<size_t>(n);
        if (len < kHeaderSize) return false;

        st.peer = from;
        st.has_peer = true;
        st.last_rx_us = esp_timer_get_time();

        const uint16_t kind = get_u16_le(buf, 4);
        const uint16_t seq = get_u16_le(buf, 6);
        const uint32_t sent_id = get_u32_le(buf, 8);
        const uint32_t rcvd_id = get_u32_le(buf, 12);
        if (sent_id != 0) {
            st.peer_id = sent_id;
        }

        switch (kind) {
            case kCtrlAreYouThere:
                st.send_control(kCtrlIAmHere, 0);
                return false;
            case kCtrlReady:
                st.send_control(kCtrlReady, 0);
                return false;
            case kCtrlPing:
                if (len == kPingSize && buf[0x10] == 0) {
                    uint8_t r[kPingSize] = {};
                    put_u32_le(r, 0, kPingSize);
                    put_u16_le(r, 4, kCtrlPing);
                    put_u16_le(r, 6, seq);
                    put_u32_le(r, 8, st.my_id);
                    put_u32_le(r, 12, st.peer_id);
                    r[0x10] = 1;  // reply
                    std::memcpy(r + 0x11, buf + 0x11, 4);
                    st.write_raw(r, sizeof(r));
                }
                return false;
            case kCtrlRetransmit:
                st.serve_retransmit(buf, len);
                return false;
            case kCtrlDisconnect:
                if (len == kControlSize) {
                    disconnected = true;
                }
                return false;
            case kCtrlIdle:
                if (len == kControlSize) return false;
                break;
            default:
                break;
        }
        if (len > kControlSize && rcvd_id == st.my_id) {
            out_len = len;
            return true;
        }
        return false;
    }

    void on_control(const uint8_t *pkt, size_t len) {
        if (len == kLoginSize) {
            uint8_t expect_user[16], expect_pass[16];
            portENTER_CRITICAL(&cred_mux);
            encode_passcode(icom_user, expect_user);
            encode_passcode(icom_pass, expect_pass);
            portEXIT_CRITICAL(&cred_mux);

            const bool ok = (std::memcmp(pkt + 0x40, expect_user, 16) == 0) &&
                            (std::memcmp(pkt + 0x50, expect_pass, 16) == 0);
            token_request = get_u16_le(pkt, 0x1A);
            token ^= static_cast<uint32_t>(esp_timer_get_time());
            if (token == 0) token = 0x4B374D44u;

            uint8_t r[kLoginRespSize] = {};
            put_u16_le(r, 0x1A, token_request);
            put_u32_le(r, 0x1C, token);
            put_u32_le(r, 0x30, ok ? 0u : kBadCredentials);
            std::memcpy(r + 0x40, "FTTH", 4);
            ctrl.send_tracked(r, sizeof(r));

            if (ok) {
                client_connected.store(true);
                set_peer_str(&ctrl.peer);
                ESP_LOGI(TAG, "Icom LAN client logged in from %s", peer_str);
            } else {
                ESP_LOGW(TAG, "Icom LAN login rejected (bad credentials)");
            }
        } else if (len == kTokenSize) {
            const uint8_t magic = pkt[0x15];
            if (magic == 0x01) {
                ESP_LOGI(TAG, "Icom LAN client returned token; closing session");
                reset_all(local_ipv4.load());
            } else if (magic == 0x02) {
                uint8_t caps[kCapabilitiesSize + kRadioCapSize];
                size_t clen = 0;
                build_capabilities(caps, clen);
                ctrl.send_tracked(caps, clen);
            } else if (magic == 0x05) {
                uint8_t r[kTokenSize] = {};
                put_u32_be(r, 0x10, kTokenSize - kHeaderSize);
                r[0x14] = 0x02;  // reply
                r[0x15] = 0x05;
                put_u16_le(r, 0x1A, token_request);
                put_u32_le(r, 0x1C, token);
                put_u16_be(r, 0x24, 0x0798);
                ctrl.send_tracked(r, sizeof(r));
            }
        } else if (len == kConnInfoSize) {
            uint8_t r[kStatusSize] = {};
            put_u16_be(r, 0x42, kCivPort);
            put_u16_be(r, 0x46, kAudioPort);
            ctrl.send_tracked(r, sizeof(r));
            audio_streaming.store(true);
            ESP_LOGI(TAG, "Icom LAN streams opened (CI-V:%u Audio:%u)", kCivPort, kAudioPort);
        }
    }

    void pump_rx_audio() {
        if (!rx_ring || !audio_streaming.load() || !audio.has_peer) {
            rx_ring_head.store(rx_ring_tail.load(std::memory_order_acquire), std::memory_order_release);
            return;
        }
        // Drain up to 4 blocks (80 ms) per tick; split each 1920 B block into two 960 B UDP packets.
        for (int b = 0; b < 4; ++b) {
            const size_t head = rx_ring_head.load(std::memory_order_relaxed);
            const size_t tail = rx_ring_tail.load(std::memory_order_acquire);
            if (head == tail) break;
            const RxPcmSlot &slot = rx_ring[head];
            if (!icom_ptt_requested.load()) {
                for (size_t off = 0; off < slot.length; off += 960) {
                    const size_t chunk = (slot.length - off > 960) ? 960 : (slot.length - off);
                    uint8_t pkt[kAudioHeaderSize + 960];
                    std::memset(pkt, 0, kAudioHeaderSize);
                    put_u16_le(pkt, 0x10, 0x0080);
                    put_u16_be(pkt, 0x12, audio.inner_seq++);
                    put_u16_be(pkt, 0x16, static_cast<uint16_t>(chunk));
                    std::memcpy(pkt + kAudioHeaderSize, slot.pcm + off, chunk);
                    audio.send_tracked(pkt, kAudioHeaderSize + chunk);
                }
            }
            rx_ring_head.store((head + 1) % kRxRingSlots, std::memory_order_release);
        }
    }
};

void icom_lan_task(void *) {
    load_credentials();

    // Allocate PSRAM (or internal fallback) RX audio ring and retransmit rings
    auto alloc_mem = [](size_t bytes) -> void * {
#if CONFIG_SPIRAM
        void *p = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p) return p;
#endif
        return heap_caps_calloc(1, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    };

    rx_ring = static_cast<RxPcmSlot *>(alloc_mem(kRxRingSlots * sizeof(RxPcmSlot)));

    IcomServer srv;
    srv.ctrl.local_port = kCtrlPort;
    srv.civ.local_port = kCivPort;
    srv.audio.local_port = kAudioPort;
    srv.ctrl.retx_cap = 32;
    srv.civ.retx_cap = 32;
    srv.audio.retx_cap = 64;
    srv.ctrl.retx = static_cast<RetxSlot *>(alloc_mem(srv.ctrl.retx_cap * sizeof(RetxSlot)));
    srv.civ.retx = static_cast<RetxSlot *>(alloc_mem(srv.civ.retx_cap * sizeof(RetxSlot)));
    srv.audio.retx = static_cast<RetxSlot *>(alloc_mem(srv.audio.retx_cap * sizeof(RetxSlot)));

    auto close_sockets = [&]() {
        if (srv.ctrl.sock >= 0) { close(srv.ctrl.sock); srv.ctrl.sock = -1; }
        if (srv.civ.sock >= 0) { close(srv.civ.sock); srv.civ.sock = -1; }
        if (srv.audio.sock >= 0) { close(srv.audio.sock); srv.audio.sock = -1; }
    };
    auto open_sockets = [&]() -> bool {
        if (srv.ctrl.sock >= 0 && srv.civ.sock >= 0 && srv.audio.sock >= 0) {
            return true;
        }
        close_sockets();
        srv.ctrl.sock = open_udp_port(kCtrlPort);
        srv.civ.sock = open_udp_port(kCivPort);
        srv.audio.sock = open_udp_port(kAudioPort);
        if (srv.ctrl.sock < 0 || srv.civ.sock < 0 || srv.audio.sock < 0) {
            ESP_LOGE(TAG, "Failed to bind Icom LAN UDP ports %u/%u/%u", kCtrlPort, kCivPort, kAudioPort);
            close_sockets();
            return false;
        }
        return true;
    };

    uint32_t last_ip = 0;

    static uint8_t pkt_buf[1600];
    static uint8_t stereo_buf[3840];  // up to 960 mono samples -> 960 stereo frames

    for (;;) {
        const uint32_t cur_ip = local_ipv4.load();
        if (!icom_enabled.load()) {
            if (client_connected.load() || srv.ctrl.has_peer) {
                srv.reset_all(cur_ip);
            }
            if (srv.ctrl.sock >= 0) {
                close_sockets();
                ESP_LOGI(TAG, "Icom LAN server stopped (protocol disabled)");
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        if (!net_up.load()) {
            // Keep UDP session intact across brief Wi-Fi reassociations;
            // the 15 s stale timeout resets the session if Wi-Fi stays down.
            if (srv.ctrl.has_peer && srv.ctrl.last_rx_us > 0 &&
                (esp_timer_get_time() - srv.ctrl.last_rx_us) > kStaleTimeoutUs) {
                srv.reset_all(cur_ip);
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        if (srv.ctrl.sock < 0) {
            if (!open_sockets()) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            last_ip = cur_ip;
            srv.reset_all(cur_ip);
            ESP_LOGI(TAG, "Icom LAN server ready on UDP %u/%u/%u (IC-705 0x%02X, user='%s')",
                     kCtrlPort, kCivPort, kAudioPort, kCivAddress, icom_user);
        }
        if (cur_ip != last_ip) {
            last_ip = cur_ip;
            srv.reset_all(cur_ip);
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv.ctrl.sock, &rfds);
        FD_SET(srv.civ.sock, &rfds);
        FD_SET(srv.audio.sock, &rfds);
        int max_fd = srv.ctrl.sock;
        if (srv.civ.sock > max_fd) max_fd = srv.civ.sock;
        if (srv.audio.sock > max_fd) max_fd = srv.audio.sock;

        timeval tv = {};
        tv.tv_usec = 5000;  // 5 ms tick for responsive RX audio + watchdog
        (void)select(max_fd + 1, &rfds, nullptr, nullptr, &tv);

        bool disconnected = false;
        size_t len = 0;

        while (srv.poll_stream(srv.ctrl, pkt_buf, sizeof(pkt_buf), len, disconnected)) {
            srv.on_control(pkt_buf, len);
        }
        while (srv.poll_stream(srv.civ, pkt_buf, sizeof(pkt_buf), len, disconnected)) {
            if (len == kOpenCloseSize) {
                srv.civ_open = (pkt_buf[0x15] == 0x04);
            } else if (len > kCivHeaderSize) {
                const uint16_t dlen = get_u16_le(pkt_buf, 0x11);
                if (dlen >= 6 && kCivHeaderSize + dlen <= len &&
                    pkt_buf[kCivHeaderSize] == 0xFE && pkt_buf[kCivHeaderSize + 1] == 0xFE) {
                    handle_civ_frame(srv.civ, pkt_buf + kCivHeaderSize, dlen);
                }
            }
        }
        while (srv.poll_stream(srv.audio, pkt_buf, sizeof(pkt_buf), len, disconnected)) {
            if (len > kAudioHeaderSize && get_u32_le(pkt_buf, 0) >= 0x20 && icom_ptt_requested.load()) {
                const uint16_t seq = get_u16_le(pkt_buf, 6);
                if (srv.tx_seq_init && seq != srv.tx_expect_seq) {
                    const uint16_t gap = static_cast<uint16_t>(seq - srv.tx_expect_seq);
                    if (gap > 0 && gap < 64) {
                        srv.tx_seq_gaps += gap;
                    }
                }
                srv.tx_expect_seq = static_cast<uint16_t>(seq + 1);
                srv.tx_seq_init = true;
                ++srv.tx_pkts;

                const uint8_t *mono = pkt_buf + kAudioHeaderSize;
                const size_t mono_bytes = len - kAudioHeaderSize;
                const size_t samples = mono_bytes / 2;
                if (samples > 0 && samples * 4 <= sizeof(stereo_buf)) {
                    for (size_t i = 0; i < samples; ++i) {
                        stereo_buf[4 * i] = mono[2 * i];
                        stereo_buf[4 * i + 1] = mono[2 * i + 1];
                        stereo_buf[4 * i + 2] = mono[2 * i];
                        stereo_buf[4 * i + 3] = mono[2 * i + 1];
                    }
                    last_tx_audio_us.store(esp_timer_get_time());
                    if (icom_lan_tx_active()) {
                        if (audio_tx_enqueue(stereo_buf, samples * 4, icom_tx_gen.load()) != ESP_OK) {
                            ++srv.tx_enq_drops;
                        }
                    }
                }
            }
        }
        if (!icom_ptt_requested.load() && srv.tx_pkts > 0) {
            ESP_LOGI(TAG, "Icom LAN TX UDP summary: pkts=%" PRIu32 " seq_gaps=%" PRIu32 " enq_drops=%" PRIu32,
                     srv.tx_pkts, srv.tx_seq_gaps, srv.tx_enq_drops);
            srv.tx_pkts = 0;
            srv.tx_seq_gaps = 0;
            srv.tx_enq_drops = 0;
            srv.tx_seq_init = false;
        }

        if (disconnected) {
            ESP_LOGI(TAG, "Icom LAN client disconnected");
            srv.reset_all(cur_ip);
            continue;
        }

        const int64_t now = esp_timer_get_time();
        if (srv.ctrl.has_peer && srv.ctrl.last_rx_us > 0 && (now - srv.ctrl.last_rx_us) > kStaleTimeoutUs) {
            ESP_LOGW(TAG, "Icom LAN client timed out; resetting session");
            srv.reset_all(cur_ip);
            continue;
        }
        if (icom_ptt_requested.load() && (now - last_tx_audio_us.load()) > kTxAudioTimeoutUs) {
            ESP_LOGW(TAG, "Icom LAN TX audio stalled for 1500 ms; requesting RX");
            icom_lan_stop_tx();
        }

        srv.pump_rx_audio();
    }
}

}  // namespace

esp_err_t start_icom_lan() {
    if (xTaskCreatePinnedToCore(icom_lan_task, "icom_lan", 8192, nullptr, 5, nullptr, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void icom_lan_set_enabled(bool enabled) {
    icom_enabled.store(enabled);
    if (!enabled) {
        icom_lan_stop_tx();
    }
}

bool icom_lan_is_enabled() {
    return icom_enabled.load();
}

void icom_lan_set_network_up(bool up, uint32_t ipv4_host_order) {
    if (up) {
        local_ipv4.store(ipv4_host_order);
    }
    net_up.store(up);
}

void icom_lan_rx_audio(const uint8_t *pcm16_mono, size_t length) {
    if (!rx_ring || !audio_streaming.load() || !pcm16_mono || length == 0 || length > 1920) {
        return;
    }
    const size_t tail = rx_ring_tail.load(std::memory_order_relaxed);
    const size_t next = (tail + 1) % kRxRingSlots;
    if (next == rx_ring_head.load(std::memory_order_acquire)) {
        return;  // ring full
    }
    rx_ring[tail].length = length;
    std::memcpy(rx_ring[tail].pcm, pcm16_mono, length);
    rx_ring_tail.store(next, std::memory_order_release);
}

bool icom_lan_client_active() {
    return client_connected.load();
}

bool icom_lan_tx_active() {
    return icom_ptt_requested.load() && k3.tx_on.load() && client_connected.load();
}

bool icom_lan_tx_confirm_pending() {
    return icom_ptt_requested.load() && !k3.tx_on.load() && client_connected.load();
}

uint32_t icom_lan_tx_generation() {
    return icom_tx_gen.load();
}

void icom_lan_stop_tx() {
    if (icom_ptt_requested.exchange(false)) {
        icom_tx_gen.fetch_add(1);
        audio_tx_flush();
        if (digibridge_rig_type() != RigType::K3) {
            cat_queue_ptt(false);
        } else {
            cat_queue_raw("RX;TQ;");
        }
        ESP_LOGW(TAG, "Icom LAN requested PTT OFF");
    }
}

void icom_lan_on_civ_reply(const uint8_t *frame, size_t len) {
    // G90 reply: FE FE E0 70 <cmd> ... FD. Update the cached radio state
    // that Icom LAN reads are served from.
    if (!frame || len < 6 || frame[2] != 0xE0 || frame[3] != g90::kAddress) return;
    const uint8_t cmd = frame[4];
    const uint8_t *payload = frame + 5;
    const size_t payload_len = len - 6;
    uint16_t level = 0;
    switch (cmd) {
        case 0x03:
        case 0x00: {
            uint32_t hz = 0;
            if (g90::decode_freq_bcd(payload, payload_len, hz)) k3.freq_hz.store(hz);
            break;
        }
        case 0x04:
            if (payload_len >= 1) {
                const unsigned md = g90::civ_to_k3_mode(payload[0], false);
                if (md) k3.mode.store(static_cast<uint8_t>(md));
            }
            break;
        case 0x26:
            if (payload_len >= 4 && payload[0] == 0x00) {
                const unsigned md = g90::civ_to_k3_mode(payload[1], payload[2] != 0);
                if (md) k3.mode.store(static_cast<uint8_t>(md));
            }
            break;
        case 0x1C:
            if (payload_len >= 2 && payload[0] == 0x00) k3.tx_on.store(payload[1] != 0);
            break;
        case 0x15:
            if (payload_len >= 3 && payload[0] == 0x02 &&
                g90::decode_level_bcd(payload + 1, payload_len - 1, level)) {
                k3.smeter_civ.store(level > 241 ? 241 : level);
            }
            break;
        case 0x14:
            if (payload_len >= 3 && payload[0] == 0x0A &&
                g90::decode_level_bcd(payload + 1, payload_len - 1, level)) {
                k3.power_civ.store(level);
            }
            break;
        case 0x0F:
            if (payload_len >= 1) k3.split.store(payload[0] != 0 ? 1 : 0);
            break;
        default:
            break;
    }
}

void icom_lan_on_ft991a_reply(const char *reply, size_t len) {
    // FT-991A answer without ';': FA<9d>, MD0<c>, TX<d>, FT<d>, PC<3d>.
    if (!reply || len < 3) return;
    auto parse_uint = [](const char *s, size_t n, uint32_t &out) -> bool {
        uint32_t v = 0;
        for (size_t i = 0; i < n; ++i) {
            if (s[i] < '0' || s[i] > '9') return false;
            v = v * 10 + static_cast<uint32_t>(s[i] - '0');
        }
        out = v;
        return true;
    };
    uint32_t val = 0;
    if (len == 11 && reply[0] == 'F' && reply[1] == 'A' && parse_uint(reply + 2, 9, val)) {
        k3.freq_hz.store(val);
    } else if (len == 4 && reply[0] == 'M' && reply[1] == 'D' && reply[2] == '0') {
        const unsigned md = ft991a::cat_to_k3_mode(reply[3]);
        if (md) k3.mode.store(static_cast<uint8_t>(md));
    } else if (len == 3 && reply[0] == 'T' && reply[1] == 'X' &&
               (reply[2] == '0' || reply[2] == '1' || reply[2] == '2')) {
        k3.tx_on.store(reply[2] != '0');
    } else if (len == 3 && reply[0] == 'F' && reply[1] == 'T' &&
               (reply[2] == '0' || reply[2] == '1')) {
        k3.split.store(reply[2] == '1' ? 1 : 0);
    } else if (len == 5 && reply[0] == 'P' && reply[1] == 'C' && parse_uint(reply + 2, 3, val)) {
        k3.rf_power.store(static_cast<uint8_t>(val > 100 ? 100 : val));
        k3.power_civ.store(static_cast<uint16_t>((val * 255u) / 100u));
    }
}

void icom_lan_on_k3_reply(const char *reply, size_t len) {
    if (!reply || len < 3) return;
    auto parse_uint = [](const char *s, size_t n, uint32_t &out) -> bool {
        if (n == 0) return false;
        uint32_t v = 0;
        for (size_t i = 0; i < n; ++i) {
            if (s[i] < '0' || s[i] > '9') return false;
            v = v * 10 + static_cast<uint32_t>(s[i] - '0');
        }
        out = v;
        return true;
    };
    uint32_t val = 0;
    if (len == 13 && reply[0] == 'F' && reply[1] == 'A' && parse_uint(reply + 2, 11, val)) {
        k3.freq_hz.store(val);
    } else if (len == 3 && reply[0] == 'M' && reply[1] == 'D' && parse_uint(reply + 2, 1, val)) {
        k3.mode.store(static_cast<uint8_t>(val));
    } else if (len == 3 && reply[0] == 'D' && reply[1] == 'T' && parse_uint(reply + 2, 1, val)) {
        k3.data_sub.store(static_cast<uint8_t>(val));
    } else if (len == 3 && reply[0] == 'T' && reply[1] == 'Q' && (reply[2] == '0' || reply[2] == '1')) {
        k3.tx_on.store(reply[2] == '1');
    } else if (len == 5 && reply[0] == 'S' && reply[1] == 'Q' && parse_uint(reply + 2, 3, val)) {
        k3.squelch.store(static_cast<uint8_t>(val > 255 ? 255 : val));
    } else if (len == 5 && reply[0] == 'R' && reply[1] == 'G' && parse_uint(reply + 2, 3, val)) {
        k3.rf_gain.store(static_cast<uint8_t>(val > 255 ? 255 : val));
    } else if (len == 5 && reply[0] == 'P' && reply[1] == 'C' && parse_uint(reply + 2, 3, val)) {
        k3.rf_power.store(static_cast<uint8_t>(val > 100 ? 100 : val));
    } else if (len == 6 && reply[0] == 'S' && reply[1] == 'M' &&
               parse_uint(reply + 2, 4, val)) {
        k3.smeter.store(static_cast<uint8_t>(val > 21 ? 21 : val));
    } else if (len == 3 && reply[0] == 'P' && reply[1] == 'A' && (reply[2] == '0' || reply[2] == '1')) {
        k3.preamp.store(reply[2] == '1' ? 1 : 0);
    } else if (len == 4 && reply[0] == 'R' && reply[1] == 'A' && parse_uint(reply + 2, 2, val)) {
        k3.atten.store(val != 0 ? 1 : 0);
    } else if (len == 3 && reply[0] == 'A' && reply[1] == 'N' && (reply[2] == '1' || reply[2] == '2')) {
        k3.antenna.store(reply[2] == '2' ? 2 : 1);
    } else if (len == 3 && reply[0] == 'A' && reply[1] == 'R' && (reply[2] == '0' || reply[2] == '1')) {
        k3.rx_ant.store(reply[2] == '1' ? 1 : 0);
    } else if (len == 3 && reply[0] == 'F' && reply[1] == 'T' && (reply[2] == '0' || reply[2] == '1')) {
        k3.split.store(reply[2] == '1' ? 1 : 0);
    }
}

void icom_lan_status(char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    if (!icom_enabled.load()) {
        std::snprintf(out, out_size,
                      "Icom LAN (IC-705 0x%02X): disabled (use 'proto icom' or 'proto both').",
                      kCivAddress);
        return;
    }
    char peer[32];
    portENTER_CRITICAL(&peer_mux);
    std::snprintf(peer, sizeof(peer), "%s", peer_str);
    portEXIT_CRITICAL(&peer_mux);
    char user[24];
    icom_lan_get_username(user, sizeof(user));
    std::snprintf(out, out_size,
                  "Icom LAN (IC-705 0x%02X): UDP %u/%u/%u; user: %s; client: %s; audio: %s; TX: %s.",
                  kCivAddress, kCtrlPort, kCivPort, kAudioPort, user, peer,
                  audio_streaming.load() ? "streaming" : "idle",
                  icom_lan_tx_active() ? "ON" : "OFF");
}

esp_err_t icom_lan_set_credentials(const char *user, const char *pass) {
    if (!user || !pass || !user[0] || !pass[0]) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(kNvsNs, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, kNvsUserKey, user);
    if (err == ESP_OK) err = nvs_set_str(h, kNvsPassKey, pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&cred_mux);
        std::snprintf(icom_user, sizeof(icom_user), "%s", user);
        std::snprintf(icom_pass, sizeof(icom_pass), "%s", pass);
        portEXIT_CRITICAL(&cred_mux);
    }
    return err;
}

void icom_lan_get_username(char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    portENTER_CRITICAL(&cred_mux);
    std::snprintf(out, out_size, "%s", icom_user);
    portEXIT_CRITICAL(&cred_mux);
}

#endif
