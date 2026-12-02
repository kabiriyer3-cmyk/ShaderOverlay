#pragma once
// LinerLyricsBridge.hpp - Lightweight, zero-dependency lyrics & playback ingestion
// engine for tryliner/desktop (Electron/React) with a 4-tier fallback cascade:
//   1. Local RFC 6455 WebSocket bridge server (127.0.0.1:24891)
//   2. Chrome DevTools Protocol (CDP) auto-attach (127.0.0.1:9222)
//   3. Windows UI Automation (IUIAutomation) scraping of Liner's Electron window
//   4. Windows SMTC (GlobalSystemMediaTransportControls) metadata + timeline fallback
//
// Zero game injection, zero external libraries (WinSock2 + COM/UIA + WinRT ABI only).

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #include <objbase.h>
  #include <oleauto.h>
  #include <uiautomation.h>
  #include <wrl/client.h>

  #if defined(_MSC_VER)
    #define SO_HAS_SMTC 1
    #include <roapi.h>
    #include <wrl/event.h>
    #include <wrl/wrappers/corewrappers.h>
    #include <windows.foundation.h>
    #include <windows.foundation.collections.h>
    #include <windows.media.control.h>
  #else
    #define SO_HAS_SMTC 0
  #endif

  #ifdef _MSC_VER
    #pragma comment(lib, "ws2_32.lib")
    #pragma comment(lib, "ole32.lib")
    #pragma comment(lib, "oleaut32.lib")
    #pragma comment(lib, "uiautomationcore.lib")
  #endif
#endif

namespace liner {

// ---------------------------------------------------------------- data model
enum class SourceKind {
    None = 0,
    WebSocket,
    CDP,
    UIAutomation,
    SMTC,
    Preview,
};

inline const wchar_t* SourceKindName(SourceKind k) {
    switch (k) {
    case SourceKind::WebSocket:    return L"Liner WebSocket";
    case SourceKind::CDP:          return L"Liner CDP";
    case SourceKind::UIAutomation: return L"Liner UIA";
    case SourceKind::SMTC:         return L"Windows SMTC";
    case SourceKind::Preview:      return L"Demo Preview";
    default:                       return L"Waiting for Liner";
    }
}

struct LyricWord {
    int64_t startMs = 0;
    int64_t endMs   = 0;
    std::wstring text;
    // Direct DOM sweep progress [0..1] when scraped without timestamps (negative = use timestamps)
    float directProgress = -1.0f;
};

struct LyricLine {
    int64_t startMs = 0;
    std::wstring text;
    std::vector<LyricWord> words;
};

struct ActiveWordState {
    std::wstring text;
    size_t charOffset = 0;
    size_t charLength = 0;
    float progress = 0.0f; // 0 = unsung, (0,1) = actively sweeping, 1 = sung
};

struct LyricsSnapshot {
    SourceKind source = SourceKind::None;
    bool playing = false;
    bool hasLyrics = false;
    bool wordLevel = false;
    std::wstring trackTitle;
    std::wstring trackArtist;
    int64_t positionMs = 0;
    int64_t durationMs = 0;
    int activeLineIndex = -1;
    std::wstring prevLine;
    std::wstring activeLine;
    std::wstring nextLine;
    float lineProgress = 0.0f;
    std::vector<ActiveWordState> words;
};

// ---------------------------------------------------------------- UTF-8 helpers
inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
#else
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp = 0;
        if (c < 0x80) { cp = c; i += 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1F) << 6) | ((uint8_t)s[i + 1] & 0x3F); i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0F) << 12) | (((uint8_t)s[i + 1] & 0x3F) << 6) | ((uint8_t)s[i + 2] & 0x3F); i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07) << 18) | (((uint8_t)s[i + 1] & 0x3F) << 12) |
                 (((uint8_t)s[i + 2] & 0x3F) << 6) | ((uint8_t)s[i + 3] & 0x3F); i += 4;
        } else { cp = '?'; i += 1; }
        out.push_back((wchar_t)cp);
    }
    return out;
#endif
}

inline void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back((char)cp);
    } else if (cp <= 0x7FF) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

// ---------------------------------------------------------------- SHA-1 & Base64 (RFC 6455)
inline void Sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
    auto rotl = [](uint32_t x, int n) -> uint32_t { return (x << n) | (x >> (32 - n)); };

    size_t paddedLen = ((len + 9 + 63) / 64) * 64;
    std::vector<uint8_t> buf(paddedLen, 0);
    if (len) memcpy(buf.data(), data, len);
    buf[len] = 0x80;
    uint64_t bitLen = (uint64_t)len * 8ull;
    for (int i = 0; i < 8; ++i) buf[paddedLen - 1 - i] = (uint8_t)(bitLen >> (i * 8));

    for (size_t chunk = 0; chunk < paddedLen; chunk += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            size_t o = chunk + (size_t)i * 4;
            w[i] = ((uint32_t)buf[o] << 24) | ((uint32_t)buf[o + 1] << 16) |
                   ((uint32_t)buf[o + 2] << 8) | (uint32_t)buf[o + 3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d);           k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d;                      k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d);    k = 0x8F1BBCDCu; }
            else             { f = b ^ c ^ d;                      k = 0xCA62C1D6u; }
            uint32_t temp = rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }

    uint32_t hs[5] = { h0, h1, h2, h3, h4 };
    for (int i = 0; i < 5; ++i) {
        out[i * 4 + 0] = (uint8_t)(hs[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(hs[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(hs[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(hs[i]);
    }
}

inline std::string Base64Encode(const uint8_t* data, size_t len) {
    static const char* kTbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)data[i] << 16) |
                     (i + 1 < len ? ((uint32_t)data[i + 1] << 8) : 0u) |
                     (i + 2 < len ? (uint32_t)data[i + 2] : 0u);
        out.push_back(kTbl[(v >> 18) & 63]);
        out.push_back(kTbl[(v >> 12) & 63]);
        out.push_back(i + 1 < len ? kTbl[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < len ? kTbl[v & 63] : '=');
    }
    return out;
}

inline std::string ComputeWebSocketAccept(const std::string& clientKey) {
    std::string combined = clientKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t hash[20];
    Sha1(reinterpret_cast<const uint8_t*>(combined.data()), combined.size(), hash);
    return Base64Encode(hash, 20);
}

// ---------------------------------------------------------------- RFC 6455 framing
struct WsFrame {
    bool fin = true;
    uint8_t opcode = 0;
    std::string payload;
};

// Try to decode one WebSocket frame from `buf`. Erases consumed bytes on success.
inline bool TryDecodeWsFrame(std::vector<uint8_t>& buf, WsFrame& out, size_t maxPayload = 2 * 1024 * 1024) {
    if (buf.size() < 2) return false;
    uint8_t b0 = buf[0], b1 = buf[1];
    bool masked = (b1 & 0x80) != 0;
    uint64_t len = b1 & 0x7F;
    size_t pos = 2;
    if (len == 126) {
        if (buf.size() < 4) return false;
        len = ((uint64_t)buf[2] << 8) | buf[3];
        pos = 4;
    } else if (len == 127) {
        if (buf.size() < 10) return false;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | buf[2 + i];
        pos = 10;
    }
    if (len > maxPayload) {
        buf.clear();
        return false;
    }
    size_t need = pos + (masked ? 4 : 0) + (size_t)len;
    if (buf.size() < need) return false;

    uint8_t mask[4] = {};
    if (masked) {
        memcpy(mask, buf.data() + pos, 4);
        pos += 4;
    }
    out.fin = (b0 & 0x80) != 0;
    out.opcode = b0 & 0x0F;
    out.payload.resize((size_t)len);
    for (size_t i = 0; i < (size_t)len; ++i) {
        out.payload[i] = (char)(masked ? (buf[pos + i] ^ mask[i & 3]) : buf[pos + i]);
    }
    buf.erase(buf.begin(), buf.begin() + (ptrdiff_t)need);
    return true;
}

inline std::vector<uint8_t> EncodeWsFrame(uint8_t opcode, const std::string& payload, bool maskClient) {
    std::vector<uint8_t> out;
    out.reserve(payload.size() + 14);
    out.push_back((uint8_t)(0x80 | (opcode & 0x0F)));
    uint8_t maskBit = maskClient ? 0x80 : 0x00;
    if (payload.size() < 126) {
        out.push_back((uint8_t)(maskBit | payload.size()));
    } else if (payload.size() <= 65535) {
        out.push_back((uint8_t)(maskBit | 126));
        out.push_back((uint8_t)((payload.size() >> 8) & 0xFF));
        out.push_back((uint8_t)(payload.size() & 0xFF));
    } else {
        out.push_back((uint8_t)(maskBit | 127));
        uint64_t l = payload.size();
        for (int i = 7; i >= 0; --i) out.push_back((uint8_t)((l >> (i * 8)) & 0xFF));
    }
    if (maskClient) {
        static std::atomic<uint32_t> s_rng{ 0x9E3779B9u };
        uint32_t m = s_rng.fetch_add(0x6D2B79F5u) ^ 0xA5A55A5Au;
        uint8_t key[4] = { (uint8_t)(m >> 24), (uint8_t)(m >> 16), (uint8_t)(m >> 8), (uint8_t)m };
        out.insert(out.end(), key, key + 4);
        for (size_t i = 0; i < payload.size(); ++i) out.push_back((uint8_t)payload[i] ^ key[i & 3]);
    } else {
        out.insert(out.end(), payload.begin(), payload.end());
    }
    return out;
}

// ---------------------------------------------------------------- lightweight JSON parser
struct JsonVal {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonVal> arr;
    std::unordered_map<std::string, JsonVal> obj;

    const JsonVal* Get(const char* k) const {
        if (type != Object) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    std::string Str(const char* k, const std::string& def = {}) const {
        const JsonVal* v = Get(k);
        return (v && v->type == String) ? v->str : def;
    }
    double Num(const char* k, double def = 0.0) const {
        const JsonVal* v = Get(k);
        return (v && v->type == Number) ? v->num : def;
    }
    bool BoolVal(const char* k, bool def = false) const {
        const JsonVal* v = Get(k);
        return (v && v->type == Bool) ? v->b : def;
    }
};

class JsonParser {
    const char* s_;
    size_t n_, p_ = 0;
    int depth_ = 0;

    JsonParser(const char* s, size_t n) : s_(s), n_(n) {}

    void SkipWs() {
        while (p_ < n_ && (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\r' || s_[p_] == '\n')) ++p_;
    }
    static int HexVal(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }
    bool ParseHex4(uint32_t& out) {
        if (p_ + 4 > n_) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            int h = HexVal(s_[p_++]);
            if (h < 0) return false;
            out = (out << 4) | (uint32_t)h;
        }
        return true;
    }
    bool ParseString(std::string& out) {
        if (p_ >= n_ || s_[p_] != '"') return false;
        ++p_;
        out.clear();
        while (p_ < n_) {
            char c = s_[p_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (p_ >= n_) return false;
                char e = s_[p_++];
                switch (e) {
                case '"': case '\\': case '/': out.push_back(e); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!ParseHex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p_ + 6 <= n_ && s_[p_] == '\\' && s_[p_ + 1] == 'u') {
                        p_ += 2;
                        uint32_t lo = 0;
                        if (!ParseHex4(lo)) return false;
                        if (lo >= 0xDC00 && lo <= 0xDFFF)
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool ParseValue(JsonVal& v) {
        if (++depth_ > 48) return false;
        SkipWs();
        if (p_ >= n_) { --depth_; return false; }
        char c = s_[p_];
        bool ok = false;
        if (c == '"') {
            v.type = JsonVal::String;
            ok = ParseString(v.str);
        } else if (c == '{') {
            ++p_;
            v.type = JsonVal::Object;
            SkipWs();
            if (p_ < n_ && s_[p_] == '}') { ++p_; ok = true; }
            else {
                ok = true;
                while (p_ < n_) {
                    SkipWs();
                    std::string key;
                    if (!ParseString(key)) { ok = false; break; }
                    SkipWs();
                    if (p_ >= n_ || s_[p_] != ':') { ok = false; break; }
                    ++p_;
                    JsonVal val;
                    if (!ParseValue(val)) { ok = false; break; }
                    v.obj[std::move(key)] = std::move(val);
                    SkipWs();
                    if (p_ < n_ && s_[p_] == ',') { ++p_; continue; }
                    if (p_ < n_ && s_[p_] == '}') { ++p_; break; }
                    ok = false; break;
                }
            }
        } else if (c == '[') {
            ++p_;
            v.type = JsonVal::Array;
            SkipWs();
            if (p_ < n_ && s_[p_] == ']') { ++p_; ok = true; }
            else {
                ok = true;
                while (p_ < n_) {
                    JsonVal el;
                    if (!ParseValue(el)) { ok = false; break; }
                    v.arr.push_back(std::move(el));
                    SkipWs();
                    if (p_ < n_ && s_[p_] == ',') { ++p_; continue; }
                    if (p_ < n_ && s_[p_] == ']') { ++p_; break; }
                    ok = false; break;
                }
            }
        } else if (c == 't' && p_ + 4 <= n_ && memcmp(s_ + p_, "true", 4) == 0) {
            p_ += 4; v.type = JsonVal::Bool; v.b = true; ok = true;
        } else if (c == 'f' && p_ + 5 <= n_ && memcmp(s_ + p_, "false", 5) == 0) {
            p_ += 5; v.type = JsonVal::Bool; v.b = false; ok = true;
        } else if (c == 'n' && p_ + 4 <= n_ && memcmp(s_ + p_, "null", 4) == 0) {
            p_ += 4; v.type = JsonVal::Null; ok = true;
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            char* end = nullptr;
            double d = strtod(s_ + p_, &end);
            if (end && end > s_ + p_) {
                p_ = (size_t)(end - s_);
                v.type = JsonVal::Number;
                v.num = d;
                ok = true;
            }
        }
        --depth_;
        return ok;
    }

public:
    static bool Parse(const std::string& text, JsonVal& out) {
        JsonParser jp{ text.c_str(), text.size() };
        return jp.ParseValue(out);
    }
};

// ---------------------------------------------------------------- timing & karaoke state
struct TrackLyricsStore {
    SourceKind source = SourceKind::None;
    bool playing = false;
    double playbackRate = 1.0;
    int64_t anchorPosMs = 0;
    std::chrono::steady_clock::time_point anchorSteady = std::chrono::steady_clock::now();
    int64_t durationMs = 0;
    std::wstring trackId;
    std::wstring trackTitle;
    std::wstring trackArtist;
    bool wordLevel = false;
    std::vector<LyricLine> lines;
    std::chrono::steady_clock::time_point lastUpdate = {};

    // Applies a Liner OverlayStatePayload JSON (or compact tick / DOM scrape payload)
    bool ApplyLinerJson(const std::string& jsonText, SourceKind src) {
        JsonVal root;
        if (!JsonParser::Parse(jsonText, root) || root.type != JsonVal::Object) return false;
        auto nowSteady = std::chrono::steady_clock::now();

        // Compact position tick (sent by CDP/WS bridge when lyrics haven't changed)
        if (root.BoolVal("tick", false)) {
            source = src;
            std::string st = root.Str("status");
            if (!st.empty()) playing = (st == "playing");
            else if (const JsonVal* pv = root.Get("playing")) playing = pv->b;
            double rate = root.Num("playbackRate", playbackRate);
            if (rate > 0.05 && rate < 4.0) playbackRate = rate;
            anchorPosMs = (int64_t)std::llround(root.Num("positionMs", (double)anchorPosMs));
            anchorSteady = nowSteady;
            lastUpdate = nowSteady;
            return true;
        }

        // Direct DOM scrape payload from Liner's OverlayLyricsTray
        if (root.BoolVal("dom", false)) {
            std::wstring lineText = Utf8ToWide(root.Str("line"));
            if (lineText.empty()) return false;
            source = src;
            playing = (root.Str("status", "playing") == "playing");
            LyricLine line;
            line.startMs = 0;
            line.text = lineText;
            if (const JsonVal* ws = root.Get("words"); ws && ws->type == JsonVal::Array) {
                for (const auto& wv : ws->arr) {
                    LyricWord w;
                    w.text = Utf8ToWide(wv.Str("text"));
                    w.directProgress = (float)std::max(0.0, std::min(1.0, wv.Num("p", 0.0)));
                    if (!w.text.empty()) line.words.push_back(std::move(w));
                }
            }
            lines.clear();
            lines.push_back(std::move(line));
            wordLevel = !lines[0].words.empty();
            anchorPosMs = 0;
            anchorSteady = nowSteady;
            lastUpdate = nowSteady;
            return true;
        }

        // Full Liner OverlayStatePayload (src/features/overlay/contracts.ts)
        source = src;
        std::string status = root.Str("status");
        if (!status.empty()) playing = (status == "playing");
        else if (const JsonVal* pv = root.Get("playing")) playing = pv->b;

        double rate = root.Num("playbackRate", 1.0);
        playbackRate = (rate > 0.05 && rate < 4.0) ? rate : 1.0;
        durationMs = (int64_t)std::llround(root.Num("durationMs", (double)durationMs));

        int64_t posMs = (int64_t)std::llround(root.Num("positionMs", 0.0));
        double posAtEpoch = root.Num("positionAt", 0.0);
        if (playing && posAtEpoch > 1e12) {
            auto sysNowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            double drift = (double)sysNowMs - posAtEpoch;
            if (drift > 0.0 && drift < 10000.0) {
                posMs += (int64_t)std::llround(drift * playbackRate);
            }
        }
        anchorPosMs = std::max<int64_t>(0, posMs);
        anchorSteady = nowSteady;

        if (const JsonVal* tr = root.Get("track"); tr && tr->type == JsonVal::Object) {
            std::wstring newId = Utf8ToWide(tr->Str("id"));
            if (!newId.empty() && newId != trackId) {
                trackId = newId;
                lines.clear();
                wordLevel = false;
            }
            trackTitle = Utf8ToWide(tr->Str("title"));
            trackArtist = Utf8ToWide(tr->Str("artist"));
            double td = tr->Num("durationMs", 0.0);
            if (td > 0.0) durationMs = (int64_t)std::llround(td);
        }

        if (const JsonVal* ly = root.Get("lyrics")) {
            if (ly->type == JsonVal::Null) {
                lines.clear();
                wordLevel = false;
            } else if (ly->type == JsonVal::Object) {
                std::wstring ltid = Utf8ToWide(ly->Str("trackId"));
                if (!ltid.empty()) trackId = ltid;
                wordLevel = ly->BoolVal("wordLevel", false);
                if (const JsonVal* arr = ly->Get("lines"); arr && arr->type == JsonVal::Array) {
                    std::vector<LyricLine> parsed;
                    parsed.reserve(arr->arr.size());
                    for (const auto& lv : arr->arr) {
                        if (lv.type != JsonVal::Object) continue;
                        LyricLine line;
                        line.startMs = (int64_t)std::llround(lv.Num("t", 0.0));
                        line.text = Utf8ToWide(lv.Str("text"));
                        if (const JsonVal* wa = lv.Get("words"); wa && wa->type == JsonVal::Array) {
                            line.words.reserve(wa->arr.size());
                            for (const auto& wv : wa->arr) {
                                if (wv.type != JsonVal::Object) continue;
                                LyricWord w;
                                w.startMs = (int64_t)std::llround(wv.Num("t", (double)line.startMs));
                                w.endMs   = (int64_t)std::llround(wv.Num("e", (double)w.startMs));
                                w.text    = Utf8ToWide(wv.Str("text"));
                                if (!w.text.empty()) line.words.push_back(std::move(w));
                            }
                            if (line.text.empty() && !line.words.empty()) {
                                for (const auto& w : line.words) line.text += w.text;
                            }
                        }
                        parsed.push_back(std::move(line));
                    }
                    std::stable_sort(parsed.begin(), parsed.end(),
                        [](const LyricLine& a, const LyricLine& b) { return a.startMs < b.startMs; });
                    lines = std::move(parsed);
                    if (!wordLevel) {
                        wordLevel = std::any_of(lines.begin(), lines.end(),
                            [](const LyricLine& l) { return !l.words.empty(); });
                    }
                }
            }
        }
        lastUpdate = nowSteady;
        return true;
    }

    int64_t LivePositionMs(std::chrono::steady_clock::time_point now) const {
        if (!playing) return anchorPosMs;
        double dtMs = std::chrono::duration<double, std::milli>(now - anchorSteady).count();
        int64_t p = anchorPosMs + (int64_t)std::llround(std::max(0.0, dtMs) * playbackRate);
        if (durationMs > 0 && p > durationMs) p = durationMs;
        return std::max<int64_t>(0, p);
    }

    void BuildSnapshot(LyricsSnapshot& out, std::chrono::steady_clock::time_point now) const {
        out = LyricsSnapshot{};
        out.source = source;
        out.playing = playing;
        out.trackTitle = trackTitle;
        out.trackArtist = trackArtist;
        out.durationMs = durationMs;
        out.positionMs = LivePositionMs(now);
        out.hasLyrics = !lines.empty();
        out.wordLevel = wordLevel;
        if (lines.empty()) return;

        // Binary search for last started line (matches tryliner/desktop overlayLyrics.ts)
        int lo = 0, hi = (int)lines.size() - 1, idx = -1;
        while (lo <= hi) {
            int mid = (lo + hi) >> 1;
            if (lines[mid].startMs <= out.positionMs) { idx = mid; lo = mid + 1; }
            else hi = mid - 1;
        }
        if (idx < 0) idx = 0;
        out.activeLineIndex = idx;

        const LyricLine& cur = lines[idx];
        out.activeLine = cur.text;
        for (int p = idx - 1; p >= 0; --p) {
            if (!lines[p].text.empty()) { out.prevLine = lines[p].text; break; }
        }
        int64_t nextLineMs = (durationMs > cur.startMs) ? std::min<int64_t>(durationMs, cur.startMs + 5000) : (cur.startMs + 5000);
        for (int n = idx + 1; n < (int)lines.size(); ++n) {
            if (!lines[n].text.empty()) {
                out.nextLine = lines[n].text;
                nextLineMs = lines[n].startMs;
                break;
            }
        }
        if (nextLineMs <= cur.startMs) nextLineMs = cur.startMs + 3000;
        out.lineProgress = (float)std::max(0.0, std::min(1.0,
            (double)(out.positionMs - cur.startMs) / (double)(nextLineMs - cur.startMs)));

        if (!cur.words.empty()) {
            // Reconstruct exact display text from words so char offsets align 1:1 with DirectWrite
            std::wstring joined;
            joined.reserve(cur.text.size() + 16);
            out.words.reserve(cur.words.size());
            for (size_t i = 0; i < cur.words.size(); ++i) {
                const LyricWord& w = cur.words[i];
                ActiveWordState ws;
                ws.text = w.text;
                ws.charOffset = joined.size();
                ws.charLength = w.text.size();
                joined += w.text;

                if (w.directProgress >= 0.0f) {
                    ws.progress = w.directProgress;
                } else {
                    int64_t nextStart = (i + 1 < cur.words.size() && cur.words[i + 1].startMs > w.startMs)
                        ? cur.words[i + 1].startMs
                        : nextLineMs;
                    int64_t endMs = (w.endMs > w.startMs) ? std::min(w.endMs, nextStart)
                        : std::min<int64_t>(nextStart, w.startMs + 480);
                    int64_t dur = endMs - w.startMs;
                    if (out.positionMs < w.startMs) {
                        ws.progress = 0.0f;
                    } else if (dur <= 120 || out.positionMs >= endMs ||
                               (i + 1 < cur.words.size() && out.positionMs >= cur.words[i + 1].startMs)) {
                        ws.progress = 1.0f;
                    } else {
                        ws.progress = (float)std::max(0.0, std::min(1.0,
                            (double)(out.positionMs - w.startMs) / (double)dur));
                    }
                }
                out.words.push_back(std::move(ws));
            }
            if (!joined.empty()) out.activeLine = std::move(joined);
        }
    }
};

inline LyricsSnapshot BuildDemoPreviewSnapshot() {
    static auto s_t0 = std::chrono::steady_clock::now();
    double elapsedMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - s_t0).count();

    struct DemoLine { int64_t t; const wchar_t* words[8]; int count; int64_t wordDur; };
    static const DemoLine kDemo[] = {
        { 0,     { L"Neon ", L"lights ", L"cutting ", L"through ", L"the ", L"midnight ", L"rain", nullptr }, 7, 460 },
        { 3600,  { L"Floating ", L"in ", L"the ", L"depth ", L"of ", L"every ", L"frame", nullptr }, 7, 480 },
        { 7400,  { L"Camera ", L"turns ", L"and ", L"shadows ", L"drift ", L"away", nullptr, nullptr }, 6, 520 },
        { 11000, { L"Synced ", L"word ", L"by ", L"word ", L"in ", L"3D ", L"space", nullptr }, 7, 460 },
    };
    const int64_t loopLen = 14800;
    int64_t pos = ((int64_t)elapsedMs) % loopLen;

    TrackLyricsStore st;
    st.source = SourceKind::Preview;
    st.playing = true;
    st.trackTitle = L"Spatial Lyrics Preview";
    st.trackArtist = L"Liner Desktop Bridge";
    st.durationMs = loopLen;
    st.anchorPosMs = pos;
    st.anchorSteady = std::chrono::steady_clock::now();
    st.wordLevel = true;
    for (const auto& dl : kDemo) {
        LyricLine line;
        line.startMs = dl.t;
        for (int i = 0; i < dl.count; ++i) {
            LyricWord w;
            w.startMs = dl.t + i * dl.wordDur;
            w.endMs   = w.startMs + dl.wordDur;
            w.text    = dl.words[i];
            line.text += w.text;
            line.words.push_back(std::move(w));
        }
        st.lines.push_back(std::move(line));
    }
    LyricsSnapshot snap;
    st.BuildSnapshot(snap, std::chrono::steady_clock::now());
    return snap;
}

#ifdef _WIN32
// ---------------------------------------------------------------- Win32 network & OS bridge
class LinerLyricsBridge {
public:
    void Start(int wsPort = 24891, int cdpPort = 9222) {
        if (running_.exchange(true)) return;
        wsPort_ = wsPort;
        cdpPort_ = cdpPort;
        worker_ = std::thread([this]() { WorkerLoop(); });
    }

    void Stop() {
        if (!running_.exchange(false)) return;
        if (worker_.joinable()) worker_.join();
    }

    ~LinerLyricsBridge() { Stop(); }

    void SetDemoPreview(bool on) { demoPreview_.store(on); }
    bool IsDemoPreview() const { return demoPreview_.load(); }

    void GetSnapshot(LyricsSnapshot& out) {
        if (demoPreview_.load()) {
            out = BuildDemoPreviewSnapshot();
            return;
        }
        std::lock_guard<std::mutex> lk(mu_);
        store_.BuildSnapshot(out, std::chrono::steady_clock::now());
    }

    SourceKind ActiveSource() {
        if (demoPreview_.load()) return SourceKind::Preview;
        std::lock_guard<std::mutex> lk(mu_);
        return store_.source;
    }

    std::wstring StatusSummary() {
        if (demoPreview_.load()) return L"Demo preview active";
        std::lock_guard<std::mutex> lk(mu_);
        std::wstring s = SourceKindName(store_.source);
        if (!store_.trackTitle.empty()) {
            s += L" \u00B7 " + store_.trackTitle;
            if (!store_.trackArtist.empty()) s += L" - " + store_.trackArtist;
        } else if (store_.source == SourceKind::None) {
            wchar_t buf[96];
            swprintf(buf, 96, L" (WS :%d / CDP :%d / UIA / SMTC)", wsPort_, cdpPort_);
            s += buf;
        }
        return s;
    }

private:
    struct WsClient {
        SOCKET sock = INVALID_SOCKET;
        bool handshakeDone = false;
        std::string httpBuf;
        std::vector<uint8_t> rxBuf;
        std::string fragBuf;
        uint8_t fragOpcode = 0;
    };

    std::atomic<bool> running_{ false };
    std::atomic<bool> demoPreview_{ false };
    int wsPort_ = 24891;
    int cdpPort_ = 9222;
    std::thread worker_;
    std::mutex mu_;
    TrackLyricsStore store_;

    // Local WebSocket server state
    SOCKET listenSock_ = INVALID_SOCKET;
    std::vector<WsClient> wsClients_;

    // CDP client state
    SOCKET cdpSock_ = INVALID_SOCKET;
    std::vector<uint8_t> cdpRx_;
    std::string cdpFrag_;
    int cdpReqId_ = 1;
    bool cdpPendingEval_ = false;
    std::chrono::steady_clock::time_point cdpLastConnectTry_{};
    std::chrono::steady_clock::time_point cdpLastEval_{};

    // UIA / SMTC state
    Microsoft::WRL::ComPtr<IUIAutomation> uia_;
    std::chrono::steady_clock::time_point lastUiaPoll_{};
    std::chrono::steady_clock::time_point lastSmtcPoll_{};
    std::wstring lastUiaLine_;

    static void SetNonBlocking(SOCKET s) {
        u_long mode = 1;
        ioctlsocket(s, FIONBIO, &mode);
    }

    static bool SendAll(SOCKET s, const void* data, size_t len) {
        const char* p = static_cast<const char*>(data);
        size_t sent = 0;
        int tries = 0;
        while (sent < len && tries < 60) {
            int n = send(s, p + sent, (int)(len - sent), 0);
            if (n > 0) { sent += (size_t)n; continue; }
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) { Sleep(2); ++tries; continue; }
            return false;
        }
        return sent == len;
    }

    // ---- Tier 1: Local RFC 6455 WebSocket Server (127.0.0.1:wsPort_) ----
    void InitWsServer() {
        listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock_ == INVALID_SOCKET) return;
        int opt = 1;
        setsockopt(listenSock_, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
        SetNonBlocking(listenSock_);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)wsPort_);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listenSock_, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(listenSock_, 4) != 0) {
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
        }
    }

    static std::string ExtractHeader(const std::string& req, const char* name) {
        std::string lowerReq = req, lowerName = name;
        for (char& c : lowerReq) c = (char)tolower((unsigned char)c);
        for (char& c : lowerName) c = (char)tolower((unsigned char)c);
        size_t pos = lowerReq.find(lowerName + ":");
        if (pos == std::string::npos) return {};
        pos += lowerName.size() + 1;
        size_t end = req.find("\r\n", pos);
        if (end == std::string::npos) end = req.size();
        while (pos < end && (req[pos] == ' ' || req[pos] == '\t')) ++pos;
        while (end > pos && (req[end - 1] == ' ' || req[end - 1] == '\t')) --end;
        return req.substr(pos, end - pos);
    }

    bool PollWsServer() {
        if (listenSock_ == INVALID_SOCKET) return false;
        while (wsClients_.size() < 4) {
            SOCKET c = accept(listenSock_, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            SetNonBlocking(c);
            WsClient cl;
            cl.sock = c;
            wsClients_.push_back(std::move(cl));
        }

        char tmp[8192];
        for (size_t i = 0; i < wsClients_.size(); ) {
            WsClient& cl = wsClients_[i];
            bool alive = true;
            for (;;) {
                int n = recv(cl.sock, tmp, sizeof(tmp), 0);
                if (n > 0) {
                    if (!cl.handshakeDone) {
                        cl.httpBuf.append(tmp, (size_t)n);
                        size_t hdrEnd = cl.httpBuf.find("\r\n\r\n");
                        if (hdrEnd != std::string::npos) {
                            std::string key = ExtractHeader(cl.httpBuf, "Sec-WebSocket-Key");
                            if (key.empty()) { alive = false; break; }
                            std::string acceptKey = ComputeWebSocketAccept(key);
                            std::string resp =
                                "HTTP/1.1 101 Switching Protocols\r\n"
                                "Upgrade: websocket\r\n"
                                "Connection: Upgrade\r\n"
                                "Sec-WebSocket-Accept: " + acceptKey + "\r\n\r\n";
                            if (!SendAll(cl.sock, resp.data(), resp.size())) { alive = false; break; }
                            cl.handshakeDone = true;
                            size_t rem = hdrEnd + 4;
                            if (rem < cl.httpBuf.size()) {
                                cl.rxBuf.insert(cl.rxBuf.end(), cl.httpBuf.begin() + (ptrdiff_t)rem, cl.httpBuf.end());
                            }
                            cl.httpBuf.clear();
                        } else if (cl.httpBuf.size() > 8192) {
                            alive = false; break;
                        }
                    } else {
                        cl.rxBuf.insert(cl.rxBuf.end(), (uint8_t*)tmp, (uint8_t*)tmp + n);
                    }
                } else if (n == 0) {
                    alive = false; break;
                } else {
                    int err = WSAGetLastError();
                    if (err != WSAEWOULDBLOCK) alive = false;
                    break;
                }
            }

            if (alive && cl.handshakeDone) {
                WsFrame fr;
                while (TryDecodeWsFrame(cl.rxBuf, fr)) {
                    if (fr.opcode == 0x8) { alive = false; break; }
                    if (fr.opcode == 0x9) {
                        auto pong = EncodeWsFrame(0xA, fr.payload, false);
                        SendAll(cl.sock, pong.data(), pong.size());
                        continue;
                    }
                    if (fr.opcode == 0x1 || fr.opcode == 0x0) {
                        if (fr.opcode == 0x1) { cl.fragBuf = std::move(fr.payload); cl.fragOpcode = 0x1; }
                        else cl.fragBuf += fr.payload;
                        if (fr.fin && cl.fragOpcode == 0x1) {
                            std::lock_guard<std::mutex> lk(mu_);
                            store_.ApplyLinerJson(cl.fragBuf, SourceKind::WebSocket);
                            cl.fragBuf.clear();
                        }
                    }
                }
            }

            if (!alive) {
                closesocket(cl.sock);
                wsClients_.erase(wsClients_.begin() + (ptrdiff_t)i);
            } else {
                ++i;
            }
        }
        return !wsClients_.empty();
    }

    // ---- Tier 2: Chrome DevTools Protocol (CDP) Client ----
    void CloseCdp() {
        if (cdpSock_ != INVALID_SOCKET) { closesocket(cdpSock_); cdpSock_ = INVALID_SOCKET; }
        cdpRx_.clear();
        cdpFrag_.clear();
        cdpPendingEval_ = false;
    }

    static bool HttpGetLocal(int port, const std::string& path, std::string& bodyOut) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
        DWORD tv = 350;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, (sockaddr*)&addr, sizeof(addr)) != 0) { closesocket(s); return false; }

        std::string req = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" +
                          std::to_string(port) + "\r\nConnection: close\r\n\r\n";
        if (!SendAll(s, req.data(), req.size())) { closesocket(s); return false; }

        std::string resp;
        char buf[4096];
        int n;
        while ((n = recv(s, buf, sizeof(buf), 0)) > 0 && resp.size() < 256 * 1024)
            resp.append(buf, (size_t)n);
        closesocket(s);

        size_t sep = resp.find("\r\n\r\n");
        if (sep == std::string::npos) return false;
        bodyOut = resp.substr(sep + 4);
        return !bodyOut.empty();
    }

    bool TryConnectCdp() {
        auto now = std::chrono::steady_clock::now();
        if (now - cdpLastConnectTry_ < std::chrono::seconds(2)) return false;
        cdpLastConnectTry_ = now;

        std::string jsonBody;
        if (!HttpGetLocal(cdpPort_, "/json", jsonBody)) return false;

        JsonVal targets;
        if (!JsonParser::Parse(jsonBody, targets) || targets.type != JsonVal::Array) return false;

        // Pick best Liner Electron page target (prefer overlay or Liner main window)
        std::string bestWsUrl;
        int bestScore = -1;
        for (const auto& t : targets.arr) {
            if (t.Str("type") != "page") continue;
            std::string wsUrl = t.Str("webSocketDebuggerUrl");
            if (wsUrl.empty()) continue;
            std::string title = t.Str("title"), url = t.Str("url");
            std::string low = title + " " + url;
            for (char& c : low) c = (char)tolower((unsigned char)c);
            int score = 0;
            if (low.find("liner") != std::string::npos) score += 10;
            if (low.find("overlay") != std::string::npos) score += 5;
            if (low.find("devtools://") != std::string::npos) score -= 50;
            if (score > bestScore) { bestScore = score; bestWsUrl = wsUrl; }
        }
        if (bestWsUrl.empty() || bestScore < 0) return false;

        size_t hostStart = bestWsUrl.find("://");
        if (hostStart == std::string::npos) return false;
        size_t pathPos = bestWsUrl.find('/', hostStart + 3);
        if (pathPos == std::string::npos) return false;
        std::string wsPath = bestWsUrl.substr(pathPos);

        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
        DWORD tv = 500;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)cdpPort_);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, (sockaddr*)&addr, sizeof(addr)) != 0) { closesocket(s); return false; }

        uint8_t nonce[16];
        for (int i = 0; i < 16; ++i) nonce[i] = (uint8_t)((GetTickCount() + i * 37) & 0xFF);
        std::string key = Base64Encode(nonce, 16);
        std::string req =
            "GET " + wsPath + " HTTP/1.1\r\n"
            "Host: 127.0.0.1:" + std::to_string(cdpPort_) + "\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: " + key + "\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        if (!SendAll(s, req.data(), req.size())) { closesocket(s); return false; }

        std::string resp;
        char buf[1024];
        while (resp.find("\r\n\r\n") == std::string::npos && resp.size() < 4096) {
            int n = recv(s, buf, sizeof(buf), 0);
            if (n <= 0) { closesocket(s); return false; }
            resp.append(buf, (size_t)n);
        }
        if (resp.find("101") == std::string::npos) { closesocket(s); return false; }

        SetNonBlocking(s);
        cdpSock_ = s;
        cdpRx_.clear();
        size_t hdrEnd = resp.find("\r\n\r\n") + 4;
        if (hdrEnd < resp.size()) cdpRx_.insert(cdpRx_.end(), resp.begin() + (ptrdiff_t)hdrEnd, resp.end());
        cdpPendingEval_ = false;
        cdpLastEval_ = {};
        return true;
    }

    static std::string BuildCdpEvalRequest(int reqId) {
        // Tailored to tryliner/desktop (electron/preload.ts + useOverlaySync.ts + playerRuntime.ts)
        static const char* kJs =
            "(()=>{"
            "const w=window;"
            "if(!w.__soLiner){"
              "w.__soLiner={st:null,seq:0,tid:'',lseq:-1};"
              "const e=w.linerElectron;"
              "if(e){"
                "if(typeof e.getOverlayInitialState==='function'){"
                  "Promise.resolve(e.getOverlayInitialState()).then(s=>{if(s){w.__soLiner.st=s;w.__soLiner.seq++;}}).catch(()=>{});"
                "}"
                "if(typeof e.onOverlayState==='function'){"
                  "try{e.onOverlayState(s=>{if(s){w.__soLiner.st=s;w.__soLiner.seq++;}});}catch{}"
                "}"
                "if(typeof e.overlayUpdateState==='function'&&!e.__soWrapped){"
                  "const orig=e.overlayUpdateState.bind(e);"
                  "e.overlayUpdateState=s=>{if(s){w.__soLiner.st=s;w.__soLiner.seq++;}return orig(s);};"
                  "e.__soWrapped=true;"
                "}"
              "}"
            "}"
            "const h=w.__soLiner,a=w.__liner_audio,st=h.st,now=Date.now();"
            "let pos=st?(st.positionMs||0):0,pl=st?(st.status==='playing'):false,rt=(st&&st.playbackRate>0)?st.playbackRate:1;"
            "if(a&&Number.isFinite(a.currentTime)){"
              "pos=Math.round(a.currentTime*1000);pl=!a.paused&&!a.ended;if(a.playbackRate>0)rt=a.playbackRate;"
            "}else if(st&&pl&&st.positionAt){"
              "pos=Math.max(0,pos+Math.round((now-st.positionAt)*rt));"
            "}"
            "if(st){"
              "const tid=(st.lyrics&&st.lyrics.trackId)||(st.track&&st.track.id)||'';"
              "if(tid!==h.tid||h.lseq!==h.seq){"
                "h.tid=tid;h.lseq=h.seq;"
                "return JSON.stringify({status:pl?'playing':'paused',track:st.track||null,positionMs:pos,positionAt:now,playbackRate:rt,durationMs:st.durationMs||0,lyrics:st.lyrics||null});"
              "}"
              "return JSON.stringify({tick:true,status:pl?'playing':'paused',positionMs:pos,positionAt:now,playbackRate:rt});"
            "}"
            "const tr=document.querySelector('[aria-live=\"off\"]');"
            "if(tr){"
              "const sp=Array.from(tr.querySelectorAll('span'));"
              "const ws=sp.map(el=>{const bp=el.style.backgroundPosition||'';const m=bp.match(/([\\d.]+)%/);return{text:el.textContent||'',p:m?Math.max(0,Math.min(1,1-parseFloat(m[1])/100)):0};}).filter(x=>x.text.trim().length>0);"
              "const lt=(tr.textContent||'').trim();"
              "if(lt)return JSON.stringify({dom:true,status:pl?'playing':'paused',line:lt,words:ws});"
            "}"
            "return '';"
            "})()";

        std::string esc;
        esc.reserve(strlen(kJs) + 64);
        for (const char* p = kJs; *p; ++p) {
            if (*p == '"' || *p == '\\') esc.push_back('\\');
            esc.push_back(*p);
        }
        return "{\"id\":" + std::to_string(reqId) +
               ",\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"" + esc +
               "\",\"returnByValue\":true}}";
    }

    bool PollCdp() {
        if (cdpSock_ == INVALID_SOCKET && !TryConnectCdp()) return false;
        auto now = std::chrono::steady_clock::now();

        if (!cdpPendingEval_ && (now - cdpLastEval_ >= std::chrono::milliseconds(140))) {
            std::string req = BuildCdpEvalRequest(cdpReqId_++);
            auto frame = EncodeWsFrame(0x1, req, true);
            if (!SendAll(cdpSock_, frame.data(), frame.size())) { CloseCdp(); return false; }
            cdpPendingEval_ = true;
            cdpLastEval_ = now;
        } else if (cdpPendingEval_ && (now - cdpLastEval_ > std::chrono::seconds(4))) {
            CloseCdp();
            return false;
        }

        char buf[8192];
        for (;;) {
            int n = recv(cdpSock_, buf, sizeof(buf), 0);
            if (n > 0) cdpRx_.insert(cdpRx_.end(), (uint8_t*)buf, (uint8_t*)buf + n);
            else if (n == 0) { CloseCdp(); return false; }
            else {
                if (WSAGetLastError() != WSAEWOULDBLOCK) { CloseCdp(); return false; }
                break;
            }
        }

        WsFrame fr;
        while (TryDecodeWsFrame(cdpRx_, fr)) {
            if (fr.opcode == 0x8) { CloseCdp(); return false; }
            if (fr.opcode == 0x9) {
                auto pong = EncodeWsFrame(0xA, fr.payload, true);
                SendAll(cdpSock_, pong.data(), pong.size());
                continue;
            }
            if (fr.opcode == 0x1 || fr.opcode == 0x0) {
                if (fr.opcode == 0x1) cdpFrag_ = std::move(fr.payload);
                else cdpFrag_ += fr.payload;
                if (fr.fin) {
                    JsonVal resp;
                    if (JsonParser::Parse(cdpFrag_, resp) && resp.Get("id")) {
                        cdpPendingEval_ = false;
                        if (const JsonVal* r1 = resp.Get("result")) {
                            if (const JsonVal* r2 = r1->Get("result")) {
                                std::string val = r2->Str("value");
                                if (!val.empty()) {
                                    std::lock_guard<std::mutex> lk(mu_);
                                    store_.ApplyLinerJson(val, SourceKind::CDP);
                                }
                            }
                        }
                    }
                    cdpFrag_.clear();
                }
            }
        }
        return cdpSock_ != INVALID_SOCKET;
    }

    // ---- Tier 3: Windows UI Automation (Liner Electron window) ----
    static bool IsLinerProcess(HWND hwnd) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (!pid) return false;
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hp) {
            wchar_t exe[MAX_PATH] = {};
            DWORD sz = MAX_PATH;
            bool match = false;
            if (QueryFullProcessImageNameW(hp, 0, exe, &sz)) {
                std::wstring path(exe);
                for (auto& ch : path) ch = (wchar_t)towlower(ch);
                match = (path.find(L"\\liner.exe") != std::wstring::npos ||
                         path.find(L"\\liner-staging.exe") != std::wstring::npos);
            }
            CloseHandle(hp);
            if (match) return true;
        }
        wchar_t title[128] = {};
        GetWindowTextW(hwnd, title, 128);
        std::wstring t(title);
        for (auto& ch : t) ch = (wchar_t)towlower(ch);
        return t.find(L"liner") != std::wstring::npos;
    }

    static bool LooksLikeLyricText(const std::wstring& s) {
        if (s.size() < 4 || s.size() > 140) return false;
        bool hasLetter = false;
        for (wchar_t c : s) {
            if (iswalpha(c) || c > 0x7F) { hasLetter = true; break; }
        }
        if (!hasLetter) return false;
        if (s == L"Liner" || s == L"No lyrics" || s == L"Instrumental" || s == L"Loading") return false;
        return true;
    }

    bool PollUiAutomation() {
        auto now = std::chrono::steady_clock::now();
        if (now - lastUiaPoll_ < std::chrono::milliseconds(300)) return false;
        lastUiaPoll_ = now;

        if (!uia_) {
            if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_IUIAutomation, (void**)uia_.GetAddressOf())))
                return false;
        }

        struct FindCtx { std::vector<HWND> wins; };
        FindCtx ctx;
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(h)) return TRUE;
            auto* c = reinterpret_cast<FindCtx*>(lp);
            if (IsLinerProcess(h)) c->wins.push_back(h);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));

        if (ctx.wins.empty()) return false;

        VARIANT varType;
        VariantInit(&varType);
        varType.vt = VT_I4;
        varType.lVal = UIA_TextControlTypeId;
        Microsoft::WRL::ComPtr<IUIAutomationCondition> cond;
        if (FAILED(uia_->CreatePropertyCondition(UIA_ControlTypePropertyId, varType, &cond)))
            return false;

        // Prefer compact Liner overlay windows (small height <= 160px) before main window
        std::sort(ctx.wins.begin(), ctx.wins.end(), [](HWND a, HWND b) {
            RECT ra{}, rb{}; GetWindowRect(a, &ra); GetWindowRect(b, &rb);
            return (ra.bottom - ra.top) < (rb.bottom - rb.top);
        });

        for (HWND hw : ctx.wins) {
            Microsoft::WRL::ComPtr<IUIAutomationElement> root;
            if (FAILED(uia_->ElementFromHandle(hw, &root)) || !root) continue;
            Microsoft::WRL::ComPtr<IUIAutomationElementArray> elems;
            if (FAILED(root->FindAll(TreeScope_Descendants, cond.Get(), &elems)) || !elems) continue;
            int count = 0;
            elems->get_Length(&count);
            int limit = std::min(count, 48);

            RECT wr{}; GetWindowRect(hw, &wr);
            bool isOverlayWin = (wr.bottom - wr.top) <= 180;
            std::wstring candidate;
            std::vector<LyricWord> wordTokens;
            for (int i = 0; i < limit; ++i) {
                Microsoft::WRL::ComPtr<IUIAutomationElement> el;
                if (FAILED(elems->GetElement(i, &el)) || !el) continue;
                BSTR bname = nullptr;
                if (SUCCEEDED(el->get_CurrentName(&bname)) && bname) {
                    std::wstring txt(bname, SysStringLen(bname));
                    SysFreeString(bname);
                    if (isOverlayWin && !txt.empty() && txt.size() < 40) {
                        RECT er{};
                        if (SUCCEEDED(el->get_CurrentBoundingRectangle(&er)) &&
                            er.top >= wr.top + 42) {
                            LyricWord w; w.text = txt; w.directProgress = 1.0f;
                            wordTokens.push_back(std::move(w));
                            candidate += txt;
                            continue;
                        }
                    }
                    if (LooksLikeLyricText(txt) && txt.size() > candidate.size()) {
                        candidate = txt;
                    }
                }
            }

            if (LooksLikeLyricText(candidate)) {
                std::lock_guard<std::mutex> lk(mu_);
                store_.source = SourceKind::UIAutomation;
                store_.playing = true;
                if (candidate != lastUiaLine_) {
                    lastUiaLine_ = candidate;
                    LyricLine ln;
                    ln.startMs = 0;
                    ln.text = candidate;
                    ln.words = std::move(wordTokens);
                    store_.lines.clear();
                    store_.lines.push_back(std::move(ln));
                    store_.wordLevel = !store_.lines[0].words.empty();
                }
                store_.lastUpdate = now;
                return true;
            }
        }
        return false;
    }

    // ---- Tier 4: Windows SMTC Fallback (MSVC / WinRT ABI) ----
#if SO_HAS_SMTC
    template <typename TRuntime, typename TOut>
    static bool WaitAsyncOp(ABI::Windows::Foundation::IAsyncOperation<TRuntime>* op, TOut** result, DWORD timeoutMs = 400) {
        if (!op) return false;
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ev) return false;
        auto cb = Microsoft::WRL::Callback<ABI::Windows::Foundation::IAsyncOperationCompletedHandler<TRuntime>>(
            [ev](ABI::Windows::Foundation::IAsyncOperation<TRuntime>*, ABI::Windows::Foundation::AsyncStatus) -> HRESULT {
                SetEvent(ev);
                return S_OK;
            });
        HRESULT hr = op->put_Completed(cb.Get());
        bool ok = false;
        if (SUCCEEDED(hr) && WaitForSingleObject(ev, timeoutMs) == WAIT_OBJECT_0) {
            ok = SUCCEEDED(op->GetResults(result));
        }
        CloseHandle(ev);
        return ok;
    }

    static std::wstring HStringToWString(HSTRING hs) {
        if (!hs) return {};
        UINT32 len = 0;
        const wchar_t* raw = WindowsGetStringRawBuffer(hs, &len);
        return raw ? std::wstring(raw, len) : std::wstring{};
    }

    bool PollSmtc() {
        using namespace ABI::Windows::Media::Control;
        using namespace ABI::Windows::Foundation;
        using Microsoft::WRL::ComPtr;
        using Microsoft::WRL::Wrappers::HStringReference;

        auto now = std::chrono::steady_clock::now();
        if (now - lastSmtcPoll_ < std::chrono::milliseconds(500)) return false;
        lastSmtcPoll_ = now;

        ComPtr<IGlobalSystemMediaTransportControlsSessionManagerStatics> statics;
        HRESULT hr = RoGetActivationFactory(
            HStringReference(RuntimeClass_Windows_Media_Control_GlobalSystemMediaTransportControlsSessionManager).Get(),
            IID_PPV_ARGS(&statics));
        if (FAILED(hr) || !statics) return false;

        ComPtr<IAsyncOperation<GlobalSystemMediaTransportControlsSessionManager*>> mgrOp;
        if (FAILED(statics->RequestAsync(&mgrOp))) return false;
        ComPtr<IGlobalSystemMediaTransportControlsSessionManager> mgr;
        if (!WaitAsyncOp(mgrOp.Get(), mgr.GetAddressOf()) || !mgr) return false;

        // Prefer Liner session if present, else current system media session
        ComPtr<IGlobalSystemMediaTransportControlsSession> session;
        ComPtr<Collections::IVectorView<GlobalSystemMediaTransportControlsSession*>> sessions;
        if (SUCCEEDED(mgr->GetSessions(&sessions)) && sessions) {
            unsigned int n = 0;
            sessions->get_Size(&n);
            for (unsigned int i = 0; i < n; ++i) {
                ComPtr<IGlobalSystemMediaTransportControlsSession> s;
                if (SUCCEEDED(sessions->GetAt(i, &s)) && s) {
                    HSTRING aumid = nullptr;
                    if (SUCCEEDED(s->get_SourceAppUserModelId(&aumid)) && aumid) {
                        std::wstring id = HStringToWString(aumid);
                        WindowsDeleteString(aumid);
                        for (auto& ch : id) ch = (wchar_t)towlower(ch);
                        if (id.find(L"liner") != std::wstring::npos) { session = s; break; }
                    }
                }
            }
        }
        if (!session) mgr->GetCurrentSession(&session);
        if (!session) return false;

        ComPtr<IAsyncOperation<GlobalSystemMediaTransportControlsSessionMediaProperties*>> propOp;
        if (FAILED(session->TryGetMediaPropertiesAsync(&propOp))) return false;
        ComPtr<IGlobalSystemMediaTransportControlsSessionMediaProperties> props;
        if (!WaitAsyncOp(propOp.Get(), props.GetAddressOf()) || !props) return false;

        HSTRING hTitle = nullptr, hArtist = nullptr;
        props->get_Title(&hTitle);
        props->get_Artist(&hArtist);
        std::wstring title = HStringToWString(hTitle);
        std::wstring artist = HStringToWString(hArtist);
        if (hTitle) WindowsDeleteString(hTitle);
        if (hArtist) WindowsDeleteString(hArtist);
        if (title.empty() && artist.empty()) return false;

        bool isPlaying = false;
        ComPtr<IGlobalSystemMediaTransportControlsSessionPlaybackInfo> pinfo;
        if (SUCCEEDED(session->GetPlaybackInfo(&pinfo)) && pinfo) {
            GlobalSystemMediaTransportControlsSessionPlaybackStatus st{};
            if (SUCCEEDED(pinfo->get_PlaybackStatus(&st)))
                isPlaying = (st == GlobalSystemMediaTransportControlsSessionPlaybackStatus_Playing);
        }

        int64_t posMs = 0, durMs = 0;
        ComPtr<IGlobalSystemMediaTransportControlsSessionTimelineProperties> tl;
        if (SUCCEEDED(session->GetTimelineProperties(&tl)) && tl) {
            TimeSpan posTs{}, endTs{};
            if (SUCCEEDED(tl->get_Position(&posTs))) posMs = posTs.Duration / 10000;
            if (SUCCEEDED(tl->get_EndTime(&endTs)))  durMs = endTs.Duration / 10000;
        }

        std::lock_guard<std::mutex> lk(mu_);
        bool higherFresh = (store_.source == SourceKind::WebSocket ||
                            store_.source == SourceKind::CDP ||
                            store_.source == SourceKind::UIAutomation) &&
                           (now - store_.lastUpdate < std::chrono::seconds(5));
        if (higherFresh) return false;

        store_.source = SourceKind::SMTC;
        store_.playing = isPlaying;
        store_.playbackRate = 1.0;
        store_.trackTitle = title;
        store_.trackArtist = artist;
        store_.anchorPosMs = std::max<int64_t>(0, posMs);
        store_.anchorSteady = now;
        store_.durationMs = std::max<int64_t>(0, durMs);
        store_.lines.clear();
        store_.wordLevel = false;
        store_.lastUpdate = now;
        return true;
    }
#else
    bool PollSmtc() { return false; }
#endif

    void WorkerLoop() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#if SO_HAS_SMTC
        RoInitialize(RO_INIT_MULTITHREADED);
#endif
        InitWsServer();

        while (running_.load()) {
            bool wsActive = PollWsServer();
            bool cdpActive = false;

            bool wsFresh = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                wsFresh = (store_.source == SourceKind::WebSocket &&
                           std::chrono::steady_clock::now() - store_.lastUpdate < std::chrono::seconds(8));
            }

            if (!wsActive && !wsFresh) {
                cdpActive = PollCdp();
            } else {
                CloseCdp();
            }

            bool cdpFresh = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                cdpFresh = (store_.source == SourceKind::CDP &&
                            std::chrono::steady_clock::now() - store_.lastUpdate < std::chrono::seconds(6));
            }

            if (!wsFresh && !cdpActive && !cdpFresh) {
                bool uiaGot = PollUiAutomation();
                if (!uiaGot) PollSmtc();
            }

            Sleep(25);
        }

        CloseCdp();
        for (auto& c : wsClients_) closesocket(c.sock);
        wsClients_.clear();
        if (listenSock_ != INVALID_SOCKET) { closesocket(listenSock_); listenSock_ = INVALID_SOCKET; }
        uia_.Reset();
#if SO_HAS_SMTC
        RoUninitialize();
#endif
        CoUninitialize();
        WSACleanup();
    }
};
#endif // _WIN32

} // namespace liner
