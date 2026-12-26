#include "lightfeather_data.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#if defined(__GNUC__) && (defined(__x86_64__) || defined(_M_X64))
#include <nmmintrin.h>
#define LIGHTFEATHER_DATA_HW_CRC32C 1
#endif

namespace lightfeather {
namespace {

// --- Binary file format constants ---
constexpr uint32_t kMagic = 0x54414443u; // "CDAT"
constexpr uint16_t kVersion = 1;
constexpr size_t kBinaryHeaderSize = 32;
constexpr uint16_t kFlagCompressed = 1;  // bit 0: payload after header is PackBits-compressed
constexpr uint32_t kCrcSeed = 0xFFFFFFFFu;
constexpr uint32_t kChecksumEntryHeaderSize = 12;
constexpr uint32_t kMaxEntriesOnLoad = 10000000u;
constexpr uint16_t kMaxKeyLength = 65535;

// --- Hash index / arena defaults ---
constexpr size_t kMinTableCapacity = 32;
constexpr size_t kMinArenaCapacity = 256;
constexpr size_t kDefaultArenaBytes = 1024;
constexpr size_t kDefaultInitialCapacity = 64;
constexpr size_t kGrowthFactor = 2;
constexpr int kMaxDefaultsDepth = 32;
constexpr int32_t kEmptySlot = -1;
constexpr int32_t kTombstoneSlot = -2;
constexpr size_t kLoadFactorNumerator = 7;   // rehash when occupied*10 >= slots*7
constexpr size_t kLoadFactorDenominator = 10;
constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

// --- CRC32C (Castagnoli) constants ---
constexpr size_t kCrcTableSize = 256;
constexpr int kBitsPerByte = 8;
constexpr uint32_t kCrc32cPolynomial = 0x82F63B78u;
constexpr uint8_t kByteMask = 0xFFu;
constexpr size_t kCrcWordBytes = 8;

// --- PackBits RLE constants ---
constexpr size_t kPackBitsMaxRun = 128;
constexpr uint8_t kPackBitsLiteralThreshold = 128; // ctrl < 128 -> literal run
constexpr size_t kPackBitsMinRepeat = 3;
constexpr size_t kPackBitsRepeatBias = 257; // repeat byte = 257 - runLength
constexpr size_t kPackBitsLiteralBias = 1;  // literal byte = literalLength - 1

// --- Text / JSON serialization constants ---
constexpr int kFloatSignificantDigits = 9;
constexpr int kDoubleSignificantDigits = 17;
constexpr size_t kNumericFormatBuffer = 64;
constexpr size_t kJsonIndentSpaces = 2;
constexpr size_t kUnicodeEscapeDigits = 4;
constexpr unsigned kUtf8OneByteLimit = 0x80;
constexpr unsigned kUtf8TwoByteLimit = 0x800;
constexpr unsigned kUtf8ContinuationMask = 0x3F;
constexpr size_t kTrueTokenLength = 4;
constexpr size_t kFalseTokenLength = 5;
constexpr size_t kNullTokenLength = 4;
constexpr uint64_t kMaxInt32AsUnsigned = 0x7FFFFFFFull;
constexpr const char* kTextConfigHeader = "# LightFeather Data config v1\n";
constexpr const char* kJsonValueKey = "@value";
constexpr const char* kJsonBlobKey = "$blob";
constexpr const char* kHexDigits = "0123456789abcdef";

// --- File I/O constants ---
constexpr size_t kMaxWriteChunk = (size_t)64 * 1024 * 1024;
constexpr const char* kTempFileSuffix = ".tmp";

inline void PutU16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & kByteMask);
    p[1] = (uint8_t)((v >> kBitsPerByte) & kByteMask);
}
inline void PutU32(uint8_t* p, uint32_t v) {
    for (size_t i = 0; i < sizeof(uint32_t); ++i)
        p[i] = (uint8_t)((v >> (i * kBitsPerByte)) & kByteMask);
}
inline uint16_t GetU16(const uint8_t* p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << kBitsPerByte));
}
inline uint32_t GetU32(const uint8_t* p) {
    uint32_t v = 0;
    for (size_t i = 0; i < sizeof(uint32_t); ++i)
        v |= (uint32_t)p[i] << (i * kBitsPerByte);
    return v;
}

struct CrcTable {
    uint32_t entries[kCrcTableSize];
    CrcTable() {
        for (uint32_t i = 0; i < kCrcTableSize; ++i) {
            uint32_t c = i;
            for (int k = 0; k < kBitsPerByte; ++k)
                c = (c & 1) ? (kCrc32cPolynomial ^ (c >> 1)) : (c >> 1);
            entries[i] = c;
        }
    }
};
const CrcTable& CrcTableRef() {
    static const CrcTable table;
    return table;
}

template <class T>
T ReadNumeric(const DataView& v, T fallback) {
    if (!v.data) return fallback;
    switch (v.type) {
    case DataType::Bool: {
        uint8_t x = 0;
        std::memcpy(&x, v.data, sizeof(x));
        return (T)(x != 0 ? 1 : 0);
    }
    case DataType::Int32: {
        int32_t x = 0;
        if (v.size < sizeof(x)) return fallback;
        std::memcpy(&x, v.data, sizeof(x));
        return (T)x;
    }
    case DataType::UInt32: {
        uint32_t x = 0;
        if (v.size < sizeof(x)) return fallback;
        std::memcpy(&x, v.data, sizeof(x));
        return (T)x;
    }
    case DataType::Int64: {
        int64_t x = 0;
        if (v.size < sizeof(x)) return fallback;
        std::memcpy(&x, v.data, sizeof(x));
        return (T)x;
    }
    case DataType::UInt64: {
        uint64_t x = 0;
        if (v.size < sizeof(x)) return fallback;
        std::memcpy(&x, v.data, sizeof(x));
        return (T)x;
    }
    case DataType::Float: {
        float x = 0.0f;
        if (v.size < sizeof(x)) return fallback;
        std::memcpy(&x, v.data, sizeof(x));
        return (T)x;
    }
    case DataType::Double: {
        double x = 0.0;
        if (v.size < sizeof(x)) return fallback;
        std::memcpy(&x, v.data, sizeof(x));
        return (T)x;
    }
    default:
        return fallback;
    }
}

inline bool IsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && IsSpace(s[a])) ++a;
    while (b > a && IsSpace(s[b - 1])) --b;
    return s.substr(a, b - a);
}
std::string EscapeString(const char* data, size_t size) {
    std::string out;
    out.reserve(size + 2);
    out.push_back('"');
    for (size_t i = 0; i < size; ++i) {
        char c = data[i];
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"':  out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:   out.push_back(c); break;
        }
    }
    out.push_back('"');
    return out;
}
bool UnescapeString(const std::string& s, std::string& out) {
    if (s.size() < 2 || s.front() != '"' || s.back() != '"') return false;
    out.clear();
    out.reserve(s.size() - 2);
    for (size_t i = 1; i + 1 < s.size(); ++i) {
        char c = s[i];
        if (c == '\\') {
            if (++i + 1 >= s.size()) return false;
            switch (s[i]) {
            case '\\': out.push_back('\\'); break;
            case '"':  out.push_back('"'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            default:   out.push_back(s[i]); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return true;
}
int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
std::string FormatDouble(double v, int digits) {
    char buf[kNumericFormatBuffer];
    std::snprintf(buf, sizeof(buf), "%.*g", digits, v);
    return buf;
}
bool ParseUnsigned(const std::string& s, uint64_t& out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    try {
        out = std::stoull(s);
        return true;
    } catch (...) {
        return false;
    }
}
bool ParseSigned(const std::string& s, int64_t& out) {
    if (s.empty()) return false;
    size_t start = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    if (start == s.size()) return false;
    for (size_t i = start; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    try {
        out = std::stoll(s);
        return true;
    } catch (...) {
        return false;
    }
}
bool ParseFloat(const std::string& s, double& out) {
    if (s.empty()) return false;
    try {
        size_t pos = 0;
        out = std::stod(s, &pos);
        return pos == s.size();
    } catch (...) {
        return false;
    }
}

// PackBits-style byte RLE: cheap, branch-light, great for configs.
// Control byte < 128 means "literal run of ctrl+1 bytes"; otherwise it encodes
// a repeat of (257 - ctrl) bytes, followed by the repeated byte.
std::vector<uint8_t> PackBits(const uint8_t* src, size_t n) {
    std::vector<uint8_t> out;
    out.reserve(n);
    size_t i = 0;
    while (i < n) {
        size_t run = 1;
        while (i + run < n && src[i + run] == src[i] && run < kPackBitsMaxRun) ++run;
        if (run >= kPackBitsMinRepeat) {
            out.push_back((uint8_t)(kPackBitsRepeatBias - run));
            out.push_back(src[i]);
            i += run;
            continue;
        }
        const size_t start = i;
        size_t lit = 0;
        while (i < n && lit < kPackBitsMaxRun) {
            size_t r = 1;
            while (i + r < n && src[i + r] == src[i] && r < kPackBitsMaxRun) ++r;
            if (r >= kPackBitsMinRepeat) break;
            ++i;
            ++lit;
        }
        out.push_back((uint8_t)(lit - kPackBitsLiteralBias));
        out.insert(out.end(), src + start, src + start + lit);
    }
    return out;
}

bool UnpackBits(const uint8_t* src, size_t n, uint8_t* dst, size_t outSize) {
    size_t i = 0, o = 0;
    while (i < n) {
        const uint8_t ctrl = src[i++];
        if (ctrl < kPackBitsLiteralThreshold) {
            const size_t count = (size_t)ctrl + kPackBitsLiteralBias;
            if (i + count > n || o + count > outSize) return false;
            std::memcpy(dst + o, src + i, count);
            i += count;
            o += count;
        } else {
            const size_t count = kPackBitsRepeatBias - ctrl;
            if (i >= n || o + count > outSize) return false;
            std::memset(dst + o, src[i++], count);
            o += count;
        }
    }
    return o == outSize;
}

// ------------------------------------------------------------
// Minimal JSON parser (objects, strings, numbers, bool, null)
// ------------------------------------------------------------
struct JsonParser {
    const std::string& s;
    size_t i = 0;
    explicit JsonParser(const std::string& text) : s(text) {}

    void SkipWs() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    }
    bool Eat(char c) {
        SkipWs();
        if (i < s.size() && s[i] == c) { ++i; return true; }
        return false;
    }
    bool ParseString(std::string& out) {
        if (!Eat('"')) return false;
        out.clear();
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i >= s.size()) return false;
                char e = s[i++];
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (i + kUnicodeEscapeDigits > s.size()) return false;
                    unsigned cp = 0;
                    for (size_t k = 0; k < kUnicodeEscapeDigits; ++k) {
                        const int v = HexVal(s[i + k]);
                        if (v < 0) return false;
                        cp = (cp << 4) | (unsigned)v;
                    }
                    i += kUnicodeEscapeDigits;
                    // UTF-8 encode (BMP only; surrogate pairs kept as-is).
                    if (cp < kUtf8OneByteLimit) {
                        out.push_back((char)cp);
                    } else if (cp < kUtf8TwoByteLimit) {
                        out.push_back((char)(0xC0 | (cp >> 6)));
                        out.push_back((char)(0x80 | (cp & kUtf8ContinuationMask)));
                    } else {
                        out.push_back((char)(0xE0 | (cp >> 12)));
                        out.push_back((char)(0x80 | ((cp >> 6) & kUtf8ContinuationMask)));
                        out.push_back((char)(0x80 | (cp & kUtf8ContinuationMask)));
                    }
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
    bool ParseNumber(std::string& out) {
        SkipWs();
        const size_t start = i;
        if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' ||
                                s[i] == 'e' || s[i] == 'E' || s[i] == '-' || s[i] == '+')) ++i;
        if (i == start) return false;
        out = s.substr(start, i - start);
        return true;
    }
    bool SkipValue() {
        SkipWs();
        if (i >= s.size()) return false;
        if (s[i] == '"') { std::string tmp; return ParseString(tmp); }
        if (s[i] == '{' || s[i] == '[') {
            const char open = s[i], close = (open == '{') ? '}' : ']';
            int depth = 0;
            while (i < s.size()) {
                char c = s[i];
                if (c == '"') { std::string tmp; if (!ParseString(tmp)) return false; continue; }
                if (c == open) ++depth;
                else if (c == close) {
                    ++i;
                    if (--depth == 0) return true;
                    continue;
                }
                ++i;
            }
            return false;
        }
        std::string num;
        if (ParseNumber(num)) return true;
        if (s.compare(i, kTrueTokenLength, "true") == 0) { i += kTrueTokenLength; return true; }
        if (s.compare(i, kFalseTokenLength, "false") == 0) { i += kFalseTokenLength; return true; }
        if (s.compare(i, kNullTokenLength, "null") == 0) { i += kNullTokenLength; return true; }
        return false;
    }
    static void Escape(std::string& out, const std::string& value) {
        out.push_back('"');
        for (unsigned char c : value) {
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[kUnicodeEscapeDigits + 4];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back((char)c);
                }
            }
        }
        out.push_back('"');
    }
};

#ifdef _WIN32
std::wstring ToWide(const std::string& utf8);
#endif

uint64_t FileStamp(const std::string& path) {
#ifdef _WIN32
    const std::wstring w = ToWide(path);
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (w.empty() || !GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &info)) return 0;
    return ((uint64_t)info.ftLastWriteTime.dwHighDateTime << 32) |
           info.ftLastWriteTime.dwLowDateTime;
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
    return (uint64_t)st.st_mtime;
#endif
}

#ifdef _WIN32
std::wstring ToWide(const std::string& utf8) {
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring wide((size_t)(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &wide[0], n);
    return wide;
}
#endif

bool WriteBytesToFile(const std::string& path, const std::vector<uint8_t>& bytes,
                      bool atomic) {
    if (path.empty()) return false;
#ifdef _WIN32
    const std::wstring wTarget = ToWide(path);
    const std::wstring wTmp = ToWide(atomic ? (path + kTempFileSuffix) : path);
    if (wTarget.empty() || wTmp.empty()) return false;
    HANDLE h = CreateFileW(wTmp.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t written = 0;
    bool ok = true;
    while (written < bytes.size()) {
        DWORD chunk = 0;
        DWORD want = (DWORD)(std::min)(bytes.size() - written, kMaxWriteChunk);
        if (!WriteFile(h, bytes.data() + written, want, &chunk, nullptr) || chunk == 0) {
            ok = false;
            break;
        }
        written += chunk;
    }
    if (ok) ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    if (!ok) {
        if (atomic) DeleteFileW(wTmp.c_str());
        return false;
    }
    if (atomic) {
        if (!MoveFileExW(wTmp.c_str(), wTarget.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(wTmp.c_str());
            return false;
        }
    }
    return true;
#else
    std::string target = atomic ? (path + kTempFileSuffix) : path;
    {
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write((const char*)bytes.data(), (std::streamsize)bytes.size());
        out.flush();
        if (!out) return false;
    }
    if (atomic) {
        std::remove(path.c_str());
        if (std::rename(target.c_str(), path.c_str()) != 0) {
            std::remove(target.c_str());
            return false;
        }
    }
    return true;
#endif
}

} // namespace

const char* DataTypeName(DataType type) {
    switch (type) {
    case DataType::Null:   return "null";
    case DataType::Bool:   return "bool";
    case DataType::Int32:  return "int32";
    case DataType::UInt32: return "uint32";
    case DataType::Int64:  return "int64";
    case DataType::UInt64: return "uint64";
    case DataType::Float:  return "float";
    case DataType::Double: return "double";
    case DataType::String: return "string";
    case DataType::Blob:   return "blob";
    }
    return "unknown";
}

bool DataView::AsBool(bool fallback) const {
    if (!IsNumeric()) return fallback;
    return ReadNumeric<uint64_t>(*this, fallback ? 1 : 0) != 0;
}
int32_t DataView::AsInt32(int32_t fallback) const { return ReadNumeric<int32_t>(*this, fallback); }
uint32_t DataView::AsUInt32(uint32_t fallback) const { return ReadNumeric<uint32_t>(*this, fallback); }
int64_t DataView::AsInt64(int64_t fallback) const { return ReadNumeric<int64_t>(*this, fallback); }
uint64_t DataView::AsUInt64(uint64_t fallback) const { return ReadNumeric<uint64_t>(*this, fallback); }
float DataView::AsFloat(float fallback) const { return ReadNumeric<float>(*this, fallback); }
double DataView::AsDouble(double fallback) const { return ReadNumeric<double>(*this, fallback); }
const char* DataView::AsCString(const char* fallback) const {
    return (type == DataType::String && data) ? (const char*)data : fallback;
}
std::string DataView::AsString(const char* fallback) const {
    if (type == DataType::String && data) return std::string((const char*)data, size);
    return fallback ? std::string(fallback) : std::string();
}

#ifdef LIGHTFEATHER_DATA_HW_CRC32C
__attribute__((target("sse4.2")))
static uint32_t Crc32cHardware(const uint8_t* p, size_t size, uint32_t crc) {
    while (size >= kCrcWordBytes) {
        uint64_t v;
        std::memcpy(&v, p, sizeof(v));
        crc = (uint32_t)_mm_crc32_u64(crc, v);
        p += kCrcWordBytes;
        size -= kCrcWordBytes;
    }
    while (size--) crc = (uint32_t)_mm_crc32_u8(crc, *p++);
    return crc;
}
#endif

uint32_t DataStore::Crc32c(const void* data, size_t size, uint32_t seed) {
    const uint8_t* p = (const uint8_t*)data;
    uint32_t crc = seed;
#ifdef LIGHTFEATHER_DATA_HW_CRC32C
    if (__builtin_cpu_supports("sse4.2")) return Crc32cHardware(p, size, crc);
#endif
    const uint32_t* table = CrcTableRef().entries;
    while (size--) crc = table[(crc ^ *p++) & kByteMask] ^ (crc >> kBitsPerByte);
    return crc;
}

// ------------------------------------------------------------
// Construction / copy / move
// ------------------------------------------------------------
DataStore::DataStore() : DataStore(kDefaultArenaBytes, kDefaultInitialCapacity) {}

DataStore::DataStore(size_t initialArenaBytes, size_t initialCapacity) {
    size_t cap = kMinTableCapacity;
    while (cap < initialCapacity) cap *= kGrowthFactor;
    m_table.assign(cap, kEmptySlot);
    m_arena.reserve((std::max)(initialArenaBytes, kMinArenaCapacity));
}

DataStore::~DataStore() {
    FlushAsync();
    {
        std::lock_guard<std::mutex> lock(m_asyncMutex);
        m_asyncStop = true;
    }
    m_asyncCv.notify_all();
    if (m_asyncThread.joinable()) m_asyncThread.join();
}

DataStore::DataStore(const DataStore& other) {
    std::shared_lock<std::shared_mutex> lock(other.m_mutex);
    m_entries = other.m_entries;
    m_arena = other.m_arena;
    m_liveCount = other.m_liveCount;
    m_tombstones = 0;
    m_dirty = other.m_dirty;
    m_defaults = other.m_defaults;
    m_table = other.m_table;
}

DataStore& DataStore::operator=(const DataStore& other) {
    if (this == &other) return *this;
    FlushAsync();
    std::shared_lock<std::shared_mutex> src(other.m_mutex);
    std::unique_lock<std::shared_mutex> dst(m_mutex);
    m_entries = other.m_entries;
    m_arena = other.m_arena;
    m_table = other.m_table;
    m_liveCount = other.m_liveCount;
    m_tombstones = 0;
    m_dirty = other.m_dirty;
    m_defaults = other.m_defaults;
    m_inTransaction = false;
    m_txSnapshot = Snapshot{};
    return *this;
}

DataStore::DataStore(DataStore&& other) noexcept {
    std::unique_lock<std::shared_mutex> src(other.m_mutex);
    m_entries = std::move(other.m_entries);
    m_arena = std::move(other.m_arena);
    m_table = std::move(other.m_table);
    m_liveCount = other.m_liveCount;
    m_tombstones = other.m_tombstones;
    m_dirty = other.m_dirty;
    m_defaults = other.m_defaults;
    other.m_liveCount = 0;
    other.m_tombstones = 0;
    other.m_table.assign(kMinTableCapacity, kEmptySlot);
    other.m_arena.clear();
    other.m_entries.clear();
}

DataStore& DataStore::operator=(DataStore&& other) noexcept {
    if (this == &other) return *this;
    FlushAsync();
    std::unique_lock<std::shared_mutex> src(other.m_mutex);
    std::unique_lock<std::shared_mutex> dst(m_mutex);
    m_entries = std::move(other.m_entries);
    m_arena = std::move(other.m_arena);
    m_table = std::move(other.m_table);
    m_liveCount = other.m_liveCount;
    m_tombstones = other.m_tombstones;
    m_dirty = other.m_dirty;
    m_defaults = other.m_defaults;
    m_inTransaction = false;
    m_txSnapshot = Snapshot{};
    other.m_liveCount = 0;
    other.m_tombstones = 0;
    other.m_table.assign(kMinTableCapacity, kEmptySlot);
    other.m_arena.clear();
    other.m_entries.clear();
    return *this;
}

// ------------------------------------------------------------
// Internal arena / hash index
// ------------------------------------------------------------
uint32_t DataStore::HashKey(const char* key, size_t len) {
    uint64_t h = kFnvOffsetBasis;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint8_t)key[i];
        h *= kFnvPrime;
    }
    return (uint32_t)(h ^ (h >> 32));
}

bool DataStore::KeyEquals(const Entry& e, const char* key, size_t len) const {
    return e.keyLength == len &&
           std::memcmp(m_arena.data() + e.keyOffset, key, len) == 0;
}

void DataStore::EnsureArena(size_t needed) {
    if (m_arena.capacity() < needed) {
        size_t cap = (std::max)(needed,
                                (std::max)(m_arena.capacity() * kGrowthFactor, kMinArenaCapacity));
        m_arena.reserve(cap);
    }
    if (m_arena.size() < needed) m_arena.resize(needed);
}

size_t DataStore::AppendArena(const void* data, size_t bytes) {
    const size_t offset = m_arena.size();
    EnsureArena(offset + bytes);
    if (bytes) std::memcpy(m_arena.data() + offset, data, bytes);
    return offset;
}

// Caller must hold m_mutex (shared or unique).
size_t DataStore::Probe(const char* key, size_t len, bool& found) const {
    found = false;
    if (m_table.empty()) return 0;
    const size_t mask = m_table.size() - 1;
    size_t slot = HashKey(key, len) & mask;
    size_t firstTombstone = m_table.size();
    for (;;) {
        const int32_t idx = m_table[slot];
        if (idx == kEmptySlot) {
            return (firstTombstone != m_table.size()) ? firstTombstone : slot;
        }
        if (idx == kTombstoneSlot) {
            if (firstTombstone == m_table.size()) firstTombstone = slot;
        } else if (KeyEquals(m_entries[(size_t)idx], key, len)) {
            found = true;
            return slot;
        }
        slot = (slot + 1) & mask;
    }
}

void DataStore::Rehash(size_t newCapacity) {
    size_t cap = kMinTableCapacity;
    while (cap < newCapacity) cap *= kGrowthFactor;
    m_table.assign(cap, kEmptySlot);
    m_tombstones = 0;
    const size_t mask = cap - 1;
    for (size_t i = 0; i < m_entries.size(); ++i) {
        const auto& e = m_entries[i];
        if (e.type == (uint8_t)DataType::Null) continue;
        size_t slot = HashKey((const char*)m_arena.data() + e.keyOffset, e.keyLength) & mask;
        while (m_table[slot] != kEmptySlot) slot = (slot + 1) & mask;
        m_table[slot] = (int32_t)i;
    }
}

void DataStore::RebuildIndex() {
    m_liveCount = 0;
    m_tombstones = 0;
    m_table.clear();
    Rehash((std::max)(m_entries.size() * kGrowthFactor, kMinTableCapacity));
    for (const auto& e : m_entries) {
        if (e.type != (uint8_t)DataType::Null) ++m_liveCount;
    }
}

const DataStore::Entry* DataStore::FindOwn(const char* key, size_t len) const {
    bool found = false;
    const size_t slot = Probe(key, len, found);
    if (!found) return nullptr;
    return &m_entries[(size_t)m_table[slot]];
}

DataView DataStore::MakeView(const Entry& e) const {
    DataView v;
    v.key = (const char*)m_arena.data() + e.keyOffset;
    v.keyLength = e.keyLength;
    v.type = (DataType)e.type;
    v.data = m_arena.data() + e.valueOffset;
    v.size = e.valueSize;
    if (v.type == DataType::String && v.size > 0) --v.size; // exclude NUL
    return v;
}

DataView DataStore::FindEffective(const char* key) const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    if (!key) return DataView{};
    const size_t len = std::strlen(key);
    const DataStore* cur = this;
    for (int depth = 0; cur && depth < kMaxDefaultsDepth; ++depth) {
        std::shared_lock<std::shared_mutex> curLock(cur->m_mutex);
        const Entry* e = cur->FindOwn(key, len);
        if (e) return cur->MakeView(*e);
        cur = cur->m_defaults;
    }
    return DataView{};
}

// ------------------------------------------------------------
// Set / get / erase
// ------------------------------------------------------------
bool DataStore::SetRaw(const char* key, size_t keyLen, DataType type,
                       const void* payload, size_t payloadSize) {
    if (!key || keyLen == 0 || keyLen > kMaxKeyLength) return false;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    bool found = false;
    size_t slot = Probe(key, keyLen, found);
    if (found) {
        Entry& e = m_entries[(size_t)m_table[slot]];
        const bool reusable = (e.type == (uint8_t)type) &&
                              (type == DataType::String || type == DataType::Blob) &&
                              e.valueSize >= payloadSize;
        if (reusable) {
            if (payloadSize) std::memcpy(m_arena.data() + e.valueOffset, payload, payloadSize);
            e.valueSize = (uint32_t)payloadSize;
        } else {
            const size_t off = AppendArena(payload, payloadSize);
            e.valueOffset = (uint32_t)off;
            e.valueSize = (uint32_t)payloadSize;
            e.type = (uint8_t)type;
        }
        m_dirty = true;
        return true;
    }

    if ((m_liveCount + m_tombstones + 1) * kLoadFactorDenominator >=
        m_table.size() * kLoadFactorNumerator) {
        Rehash((m_liveCount + 1) * kGrowthFactor);
        slot = Probe(key, keyLen, found);
    }
    const size_t keyOff = AppendArena(key, keyLen);
    const size_t valOff = AppendArena(payload, payloadSize);
    Entry e;
    e.keyOffset = (uint32_t)keyOff;
    e.keyLength = (uint16_t)keyLen;
    e.valueOffset = (uint32_t)valOff;
    e.valueSize = (uint32_t)payloadSize;
    e.type = (uint8_t)type;
    const int32_t oldSlot = m_table[slot];
    m_entries.push_back(e);
    m_table[slot] = (int32_t)(m_entries.size() - 1);
    if (oldSlot == kTombstoneSlot) --m_tombstones;
    ++m_liveCount;
    m_dirty = true;
    return true;
}

bool DataStore::Set(const char* key, bool v) {
    uint8_t raw = v ? 1 : 0;
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::Bool, &raw, sizeof(raw));
}
bool DataStore::Set(const char* key, int32_t v) {
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::Int32, &v, sizeof(v));
}
bool DataStore::Set(const char* key, uint32_t v) {
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::UInt32, &v, sizeof(v));
}
bool DataStore::Set(const char* key, int64_t v) {
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::Int64, &v, sizeof(v));
}
bool DataStore::Set(const char* key, uint64_t v) {
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::UInt64, &v, sizeof(v));
}
bool DataStore::Set(const char* key, float v) {
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::Float, &v, sizeof(v));
}
bool DataStore::Set(const char* key, double v) {
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::Double, &v, sizeof(v));
}
bool DataStore::Set(const char* key, const char* v) {
    if (!v) return false;
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::String, v, std::strlen(v) + 1);
}
bool DataStore::Set(const char* key, const std::string& v) {
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::String, v.data(), v.size() + 1);
}
bool DataStore::Set(const char* key, const void* blob, size_t bytes) {
    if (!blob && bytes > 0) return false;
    return SetRaw(key, key ? std::strlen(key) : 0, DataType::Blob, blob, bytes);
}

bool DataStore::GetBool(const char* key, bool fallback) const {
    return FindEffective(key).AsBool(fallback);
}
int32_t DataStore::GetInt32(const char* key, int32_t fallback) const {
    return FindEffective(key).AsInt32(fallback);
}
uint32_t DataStore::GetUInt32(const char* key, uint32_t fallback) const {
    return FindEffective(key).AsUInt32(fallback);
}
int64_t DataStore::GetInt64(const char* key, int64_t fallback) const {
    return FindEffective(key).AsInt64(fallback);
}
uint64_t DataStore::GetUInt64(const char* key, uint64_t fallback) const {
    return FindEffective(key).AsUInt64(fallback);
}
float DataStore::GetFloat(const char* key, float fallback) const {
    return FindEffective(key).AsFloat(fallback);
}
double DataStore::GetDouble(const char* key, double fallback) const {
    return FindEffective(key).AsDouble(fallback);
}
const char* DataStore::GetCString(const char* key, const char* fallback) const {
    return FindEffective(key).AsCString(fallback);
}
std::string DataStore::GetString(const char* key, const char* fallback) const {
    return FindEffective(key).AsString(fallback);
}
size_t DataStore::GetBlob(const char* key, void* out, size_t maxBytes) const {
    DataView v = FindEffective(key);
    if (v.type != DataType::Blob || !v.data) return 0;
    const size_t n = (std::min)(v.size, maxBytes);
    if (out && n) std::memcpy(out, v.data, n);
    return n;
}

DataType DataStore::TypeOf(const char* key) const { return FindEffective(key).type; }
bool DataStore::Has(const char* key) const { return TypeOf(key) != DataType::Null; }

bool DataStore::HasOwn(const char* key) const {
    if (!key) return false;
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    return FindOwn(key, std::strlen(key)) != nullptr;
}

bool DataStore::Erase(const char* key) {
    if (!key) return false;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    bool found = false;
    const size_t slot = Probe(key, std::strlen(key), found);
    if (!found) return false;
    m_entries[(size_t)m_table[slot]].type = (uint8_t)DataType::Null;
    m_table[slot] = kTombstoneSlot;
    --m_liveCount;
    ++m_tombstones;
    m_dirty = true;
    return true;
}

void DataStore::Clear() {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    m_entries.clear();
    m_arena.clear();
    m_liveCount = 0;
    m_tombstones = 0;
    m_table.assign(kMinTableCapacity, kEmptySlot);
    m_dirty = true;
}

void DataStore::Compact() {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    std::vector<Entry> live;
    live.reserve(m_liveCount);
    std::vector<uint8_t> arena;
    arena.reserve(m_arena.size());
    for (const auto& e : m_entries) {
        if (e.type == (uint8_t)DataType::Null) continue;
        Entry ne = e;
        ne.keyOffset = (uint32_t)arena.size();
        const char* k = (const char*)m_arena.data() + e.keyOffset;
        arena.insert(arena.end(), k, k + e.keyLength);
        ne.valueOffset = (uint32_t)arena.size();
        const uint8_t* v = m_arena.data() + e.valueOffset;
        arena.insert(arena.end(), v, v + e.valueSize);
        live.push_back(ne);
    }
    m_entries = std::move(live);
    m_arena = std::move(arena);
    RebuildIndex();
}

size_t DataStore::Size() const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    return m_liveCount;
}
size_t DataStore::ArenaBytes() const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    return m_arena.capacity();
}
size_t DataStore::LiveBytes() const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    size_t sum = 0;
    for (const auto& e : m_entries) {
        if (e.type != (uint8_t)DataType::Null) sum += e.keyLength + e.valueSize;
    }
    return sum;
}

void DataStore::Reserve(size_t entries) {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    const size_t want = (std::max)(entries * kGrowthFactor, kMinTableCapacity);
    if (want > m_table.size()) Rehash(want);
}

size_t DataStore::ErasePrefix(const char* prefix) {
    if (!prefix) return 0;
    const size_t prefixLen = std::strlen(prefix);
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    std::vector<std::string> keys;
    keys.reserve(m_liveCount);
    for (const auto& e : m_entries) {
        if (e.type == (uint8_t)DataType::Null) continue;
        if (e.keyLength < prefixLen) continue;
        const char* k = (const char*)m_arena.data() + e.keyOffset;
        if (std::memcmp(k, prefix, prefixLen) == 0) keys.emplace_back(k, e.keyLength);
    }
    size_t removed = 0;
    for (const auto& key : keys) {
        bool found = false;
        const size_t slot = Probe(key.c_str(), key.size(), found);
        if (!found) continue;
        m_entries[(size_t)m_table[slot]].type = (uint8_t)DataType::Null;
        m_table[slot] = kTombstoneSlot;
        --m_liveCount;
        ++m_tombstones;
        ++removed;
    }
    if (removed) m_dirty = true;
    return removed;
}

bool DataStore::Rename(const char* oldKey, const char* newKey) {
    if (!oldKey || !newKey) return false;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    const size_t oldLen = std::strlen(oldKey);
    if (std::strcmp(oldKey, newKey) == 0) {
        bool foundSame = false;
        Probe(oldKey, oldLen, foundSame);
        return foundSame;
    }
    bool found = false;
    const size_t oldSlot = Probe(oldKey, oldLen, found);
    if (!found) return false;
    const Entry& old = m_entries[(size_t)m_table[oldSlot]];
    const DataType type = (DataType)old.type;
    const uint32_t valueSize = old.valueSize;
    std::vector<uint8_t> value(m_arena.data() + old.valueOffset,
                               m_arena.data() + old.valueOffset + valueSize);
    // Erase old
    m_entries[(size_t)m_table[oldSlot]].type = (uint8_t)DataType::Null;
    m_table[oldSlot] = kTombstoneSlot;
    --m_liveCount;
    ++m_tombstones;
    // Insert new (reuses SetRaw logic inline)
    const size_t keyLen = std::strlen(newKey);
    if (keyLen == 0 || keyLen > kMaxKeyLength) { m_dirty = true; return false; }
    bool foundNew = false;
    size_t slot = Probe(newKey, keyLen, foundNew);
    if (foundNew) {
        Entry& e = m_entries[(size_t)m_table[slot]];
        const size_t off = AppendArena(value.data(), value.size());
        e.valueOffset = (uint32_t)off;
        e.valueSize = valueSize;
        e.type = (uint8_t)type;
    } else {
        if ((m_liveCount + m_tombstones + 1) * kLoadFactorDenominator >= m_table.size() * kLoadFactorNumerator) {
            Rehash((m_liveCount + 1) * kGrowthFactor);
            slot = Probe(newKey, keyLen, foundNew);
        }
        const size_t keyOff = AppendArena(newKey, keyLen);
        const size_t valOff = AppendArena(value.data(), value.size());
        Entry e;
        e.keyOffset = (uint32_t)keyOff;
        e.keyLength = (uint16_t)keyLen;
        e.valueOffset = (uint32_t)valOff;
        e.valueSize = valueSize;
        e.type = (uint8_t)type;
        const int32_t oldSlot2 = m_table[slot];
        m_entries.push_back(e);
        m_table[slot] = (int32_t)(m_entries.size() - 1);
        if (oldSlot2 == kTombstoneSlot) --m_tombstones;
        ++m_liveCount;
    }
    m_dirty = true;
    return true;
}

bool DataStore::SetView(const char* key, const DataView& view) {
    if (!key) return false;
    const size_t keyLen = std::strlen(key);
    if (view.type == DataType::Null) return SetRaw(key, keyLen, DataType::Null, nullptr, 0);
    if (view.type == DataType::String) {
        // DataView.size excludes NUL; SetRaw for string expects payload including NUL.
        std::string s(static_cast<const char*>(view.data), view.size);
        return Set(key, s);
    }
    if (view.type == DataType::Blob) {
        return Set(key, view.data, view.size);
    }
    // fixed-size numeric/bool
    size_t sz = view.size;
    if (sz == 0) {
        switch (view.type) {
        case DataType::Bool: sz = 1; break;
        case DataType::Int32: case DataType::UInt32: case DataType::Float: sz = 4; break;
        case DataType::Int64: case DataType::UInt64: case DataType::Double: sz = 8; break;
        default: break;
        }
    }
    return SetRaw(key, keyLen, view.type, view.data, sz);
}
bool DataStore::IsDirty() const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    return m_dirty;
}
void DataStore::MarkClean() {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    m_dirty = false;
}

std::vector<std::string> DataStore::Keys(const char* prefix) const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    const size_t plen = prefix ? std::strlen(prefix) : 0;
    std::vector<std::string> keys;
    keys.reserve(m_liveCount);
    for (const auto& e : m_entries) {
        if (e.type == (uint8_t)DataType::Null) continue;
        const char* k = (const char*)m_arena.data() + e.keyOffset;
        if (plen && (e.keyLength < plen || std::memcmp(k, prefix, plen) != 0)) continue;
        keys.emplace_back(k, e.keyLength);
    }
    std::sort(keys.begin(), keys.end());
    return keys;
}

size_t DataStore::Count(const char* prefix) const { return Keys(prefix).size(); }

void DataStore::Merge(const DataStore& other, bool overwrite) {
    if (this == &other) return;
    struct Item {
        std::string key;
        DataType type;
        std::vector<uint8_t> value;
    };
    std::vector<Item> items;
    {
        std::shared_lock<std::shared_mutex> lock(other.m_mutex);
        items.reserve(other.m_liveCount);
        for (const auto& e : other.m_entries) {
            if (e.type == (uint8_t)DataType::Null) continue;
            Item it;
            it.key.assign((const char*)other.m_arena.data() + e.keyOffset, e.keyLength);
            it.type = (DataType)e.type;
            it.value.assign(other.m_arena.data() + e.valueOffset,
                            other.m_arena.data() + e.valueOffset + e.valueSize);
            items.push_back(std::move(it));
        }
    }
    for (const auto& it : items) {
        if (!overwrite && HasOwn(it.key.c_str())) continue;
        SetRaw(it.key.c_str(), it.key.size(), it.type, it.value.data(), it.value.size());
    }
}

DataStore::Stats DataStore::GetStats() const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    Stats st;
    st.entries = m_liveCount;
    st.tombstones = m_tombstones;
    st.tableSlots = m_table.size();
    st.arenaCapacity = m_arena.capacity();
    st.arenaUsed = m_arena.size();
    st.loadFactor = m_table.empty() ? 0.0f
                                   : (float)(m_liveCount + m_tombstones) / (float)m_table.size();
    return st;
}

uint32_t DataStore::Checksum() const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    std::vector<const Entry*> live;
    live.reserve(m_liveCount);
    for (const auto& e : m_entries) {
        if (e.type != (uint8_t)DataType::Null) live.push_back(&e);
    }
    std::sort(live.begin(), live.end(), [this](const Entry* a, const Entry* b) {
        const char* ka = (const char*)m_arena.data() + a->keyOffset;
        const char* kb = (const char*)m_arena.data() + b->keyOffset;
        const size_t n = (std::min)(a->keyLength, b->keyLength);
        const int cmp = std::memcmp(ka, kb, n);
        return cmp != 0 ? (cmp < 0) : (a->keyLength < b->keyLength);
    });
    uint32_t state = kCrcSeed;
    for (const Entry* e : live) {
        uint8_t hdr[kChecksumEntryHeaderSize]{};
        PutU32(hdr, e->keyLength);
        PutU32(hdr + 4, e->valueSize);
        hdr[8] = e->type;
        state = Crc32c(hdr, sizeof(hdr), state);
        state = Crc32c(m_arena.data() + e->keyOffset, e->keyLength, state);
        state = Crc32c(m_arena.data() + e->valueOffset, e->valueSize, state);
    }
    return ~state;
}

void DataStore::SetDefaults(const DataStore* defaults) {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    m_defaults = defaults;
}

// ------------------------------------------------------------
// Binary serialization
// ------------------------------------------------------------
std::vector<uint8_t> DataStore::MakeBinarySnapshot(bool compress) const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    std::vector<const Entry*> live;
    live.reserve(m_liveCount);
    for (const auto& e : m_entries) {
        if (e.type != (uint8_t)DataType::Null) live.push_back(&e);
    }
    std::vector<uint8_t> compactArena;
    compactArena.reserve(LiveBytes());
    std::vector<Entry> compactEntries;
    compactEntries.reserve(live.size());
    for (const Entry* ep : live) {
        const Entry& e = *ep;
        Entry ne = e;
        ne.keyOffset = (uint32_t)compactArena.size();
        const uint8_t* k = m_arena.data() + e.keyOffset;
        compactArena.insert(compactArena.end(), k, k + e.keyLength);
        ne.valueOffset = (uint32_t)compactArena.size();
        const uint8_t* v = m_arena.data() + e.valueOffset;
        compactArena.insert(compactArena.end(), v, v + e.valueSize);
        compactEntries.push_back(ne);
    }

    std::vector<uint8_t> out;
    out.resize(kBinaryHeaderSize + compactEntries.size() * sizeof(Entry) + compactArena.size());
    uint8_t* p = out.data();
    PutU32(p, kMagic);
    PutU16(p + 4, kVersion);
    PutU16(p + 6, 0); // flags, updated below when compressed
    PutU32(p + 8, (uint32_t)compactEntries.size());
    PutU32(p + 12, (uint32_t)compactArena.size());
    for (size_t i = 0; i < compactEntries.size(); ++i) {
        uint8_t* dst = p + kBinaryHeaderSize + i * sizeof(Entry);
        const Entry& e = compactEntries[i];
        PutU32(dst, e.keyOffset);
        PutU32(dst + 4, e.valueOffset);
        PutU32(dst + 8, e.valueSize);
        PutU16(dst + 12, e.keyLength);
        dst[14] = e.type;
        dst[15] = 0;
    }
    if (!compactArena.empty()) {
        std::memcpy(p + kBinaryHeaderSize + compactEntries.size() * sizeof(Entry),
                    compactArena.data(), compactArena.size());
    }
    if (!compress) {
        const uint32_t crc = ~Crc32c(p + kBinaryHeaderSize,
                                     out.size() - kBinaryHeaderSize, kCrcSeed);
        PutU32(p + 16, crc);
        return out;
    }

    std::vector<uint8_t> packed = PackBits(p + kBinaryHeaderSize,
                                           out.size() - kBinaryHeaderSize);
    std::vector<uint8_t> compressed(kBinaryHeaderSize + packed.size());
    std::memcpy(compressed.data(), p, kBinaryHeaderSize);
    std::memcpy(compressed.data() + kBinaryHeaderSize, packed.data(), packed.size());
    PutU16(compressed.data() + 6, kFlagCompressed);
    const uint32_t crc = ~Crc32c(compressed.data() + kBinaryHeaderSize, packed.size(), kCrcSeed);
    PutU32(compressed.data() + 16, crc);
    return compressed;
}

std::vector<uint8_t> DataStore::SerializeBinary() const {
    return MakeBinarySnapshot(false);
}

void DataStore::ReplaceFrom(size_t entryCount, const Entry* entries,
                            const uint8_t* arena, size_t arenaSize) {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    m_entries.assign(entries, entries + entryCount);
    m_arena.assign(arena, arena + arenaSize);
    RebuildIndex();
    m_dirty = false;
}

bool DataStore::DeserializeBinary(const void* data, size_t size) {
    if (!data || size < kBinaryHeaderSize) return false;
    const uint8_t* p = (const uint8_t*)data;
    if (GetU32(p) != kMagic || GetU16(p + 4) != kVersion) return false;
    const uint16_t flags = GetU16(p + 6);
    const uint32_t count = GetU32(p + 8);
    const uint32_t arenaSize = GetU32(p + 12);
    const uint32_t checksum = GetU32(p + 16);
    const size_t expected = kBinaryHeaderSize + (size_t)count * sizeof(Entry) + arenaSize;
    if (count > kMaxEntriesOnLoad) return false;
    if ((flags & kFlagCompressed) == 0 && expected != size) return false;
    const uint32_t crc = ~Crc32c(p + kBinaryHeaderSize,
                                 size - kBinaryHeaderSize, kCrcSeed);
    if (crc != checksum) return false;

    std::vector<uint8_t> unpacked;
    if (flags & kFlagCompressed) {
        unpacked.resize(expected);
        std::memcpy(unpacked.data(), p, kBinaryHeaderSize);
        if (!UnpackBits(p + kBinaryHeaderSize, size - kBinaryHeaderSize,
                        unpacked.data() + kBinaryHeaderSize,
                        expected - kBinaryHeaderSize)) return false;
        p = unpacked.data();
    }

    std::vector<Entry> entries(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* src = p + kBinaryHeaderSize + (size_t)i * sizeof(Entry);
        Entry& e = entries[i];
        e.keyOffset = GetU32(src);
        e.valueOffset = GetU32(src + 4);
        e.valueSize = GetU32(src + 8);
        e.keyLength = GetU16(src + 12);
        e.type = src[14];
        e.reserved = src[15];
        if (e.type > (uint8_t)DataType::Blob || e.keyLength == 0) return false;
        if ((size_t)e.keyOffset + e.keyLength > arenaSize) return false;
        if ((size_t)e.valueOffset + e.valueSize > arenaSize) return false;
        if (e.type == (uint8_t)DataType::String && e.valueSize == 0) return false;
    }
    ReplaceFrom(count, entries.data(),
                p + kBinaryHeaderSize + (size_t)count * sizeof(Entry), arenaSize);
    return true;
}

bool DataStore::LoadBinary(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamsize sz = in.tellg();
    if (sz < (std::streamsize)kBinaryHeaderSize) return false;
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf((size_t)sz);
    if (!in.read((char*)buf.data(), sz)) return false;
    return DeserializeBinary(buf.data(), buf.size());
}

bool DataStore::SaveBinary(const std::string& path, bool atomic, bool compress) const {
    return WriteBytesToFile(path, MakeBinarySnapshot(compress), atomic);
}

// ------------------------------------------------------------
// Text config format
// ------------------------------------------------------------
std::string DataStore::SerializeText() const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    std::vector<const Entry*> live;
    live.reserve(m_liveCount);
    for (const auto& e : m_entries) {
        if (e.type != (uint8_t)DataType::Null) live.push_back(&e);
    }
    std::sort(live.begin(), live.end(), [this](const Entry* a, const Entry* b) {
        const char* ka = (const char*)m_arena.data() + a->keyOffset;
        const char* kb = (const char*)m_arena.data() + b->keyOffset;
        const size_t n = (std::min)(a->keyLength, b->keyLength);
        const int cmp = std::memcmp(ka, kb, n);
        return cmp != 0 ? (cmp < 0) : (a->keyLength < b->keyLength);
    });

    std::string out = kTextConfigHeader;
    std::string currentSection;
    auto writeEntry = [&](const Entry* ep, const std::string& name) {
        DataView v = MakeView(*ep);
        std::string literal;
        switch (v.type) {
        case DataType::Bool:   literal = v.AsBool() ? "true" : "false"; break;
        case DataType::Int32:  literal = std::to_string(v.AsInt32()); break;
        case DataType::UInt32: literal = std::to_string(v.AsUInt32()) + "u"; break;
        case DataType::Int64:  literal = std::to_string(v.AsInt64()) + "L"; break;
        case DataType::UInt64: literal = std::to_string(v.AsUInt64()) + "UL"; break;
        case DataType::Float:  literal = FormatDouble(v.AsFloat(), kFloatSignificantDigits) + "f"; break;
        case DataType::Double: literal = FormatDouble(v.AsDouble(), kDoubleSignificantDigits); break;
        case DataType::String: literal = EscapeString((const char*)v.data, v.size); break;
        case DataType::Blob: {
            literal = "0x";
            const uint8_t* bytes = (const uint8_t*)v.data;
            for (size_t i = 0; i < v.size; ++i) {
                literal.push_back(kHexDigits[bytes[i] >> 4]);
                literal.push_back(kHexDigits[bytes[i] & 0xF]);
            }
            break;
        }
        default: return;
        }
        out += name + "=" + literal + "\n";
    };

    for (const Entry* e : live) {
        const std::string key((const char*)m_arena.data() + e->keyOffset, e->keyLength);
        const size_t dot = key.find('.');
        if (dot == std::string::npos) {
            if (!currentSection.empty()) { out += "[]\n"; currentSection.clear(); }
            writeEntry(e, key);
        }
    }
    for (const Entry* e : live) {
        const std::string key((const char*)m_arena.data() + e->keyOffset, e->keyLength);
        const size_t dot = key.find('.');
        if (dot == std::string::npos || dot == 0 || dot + 1 == key.size()) continue;
        const std::string section = key.substr(0, dot);
        if (section != currentSection) {
            out += "[" + section + "]\n";
            currentSection = section;
        }
        writeEntry(e, key.substr(dot + 1));
    }
    return out;
}

bool DataStore::DeserializeText(const std::string& text) {
    DataStore tmp;
    std::string prefix;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = Trim(line);
        if (t.empty() || t[0] == '#') continue;
        if (t[0] == '[' && t.back() == ']') {
            const std::string sec = Trim(t.substr(1, t.size() - 2));
            prefix = sec.empty() ? std::string() : (sec + ".");
            continue;
        }
        const size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = Trim(t.substr(0, eq));
        const std::string lit = Trim(t.substr(eq + 1));
        if (key.empty()) return false;
        const std::string fullKey = prefix + key;

        if (!lit.empty() && lit[0] == '"') {
            std::string s;
            if (!UnescapeString(lit, s)) return false;
            tmp.Set(fullKey.c_str(), s);
        } else if (lit.size() >= 2 && lit[0] == '0' && (lit[1] == 'x' || lit[1] == 'X')) {
            const std::string hex = lit.substr(2);
            if (hex.size() % 2 != 0) return false;
            std::vector<uint8_t> bytes;
            bytes.reserve(hex.size() / 2);
            for (size_t i = 0; i < hex.size(); i += 2) {
                int hi = HexVal(hex[i]), lo = HexVal(hex[i + 1]);
                if (hi < 0 || lo < 0) return false;
                bytes.push_back((uint8_t)((hi << 4) | lo));
            }
            tmp.Set(fullKey.c_str(), bytes.data(), bytes.size());
        } else {
            std::string lower = lit;
            for (char& c : lower) c = (char)std::tolower((unsigned char)c);
            if (lower == "true" || lower == "false") {
                tmp.Set(fullKey.c_str(), lower == "true");
            } else if (lower.size() > 1 && lower.compare(lower.size() - 2, 2, "ul") == 0) {
                uint64_t u = 0;
                if (!ParseUnsigned(lower.substr(0, lower.size() - 2), u)) return false;
                tmp.Set(fullKey.c_str(), u);
            } else if (!lower.empty() && lower.back() == 'l') {
                int64_t i = 0;
                if (!ParseSigned(lower.substr(0, lower.size() - 1), i)) return false;
                tmp.Set(fullKey.c_str(), i);
            } else if (!lower.empty() && lower.back() == 'u') {
                uint64_t u = 0;
                if (!ParseUnsigned(lower.substr(0, lower.size() - 1), u) ||
                    u > (uint64_t)std::numeric_limits<uint32_t>::max())
                    return false;
                tmp.Set(fullKey.c_str(), (uint32_t)u);
            } else if (!lower.empty() && lower.back() == 'f') {
                double d = 0.0;
                if (!ParseFloat(lower.substr(0, lower.size() - 1), d)) return false;
                tmp.Set(fullKey.c_str(), (float)d);
            } else {
                int64_t i = 0;
                uint64_t u = 0;
                double d = 0.0;
                if (ParseSigned(lit, i)) {
                    if (i >= std::numeric_limits<int32_t>::min() &&
                        i <= std::numeric_limits<int32_t>::max())
                        tmp.Set(fullKey.c_str(), (int32_t)i);
                    else
                        tmp.Set(fullKey.c_str(), i);
                } else if (ParseUnsigned(lit, u)) {
                    tmp.Set(fullKey.c_str(), u);
                } else if (ParseFloat(lit, d)) {
                    tmp.Set(fullKey.c_str(), d);
                } else {
                    tmp.Set(fullKey.c_str(), lit);
                }
            }
        }
    }
    ReplaceFrom(tmp.m_liveCount, tmp.m_entries.data(), tmp.m_arena.data(), tmp.m_arena.size());
    return true;
}

bool DataStore::LoadText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    return DeserializeText(ss.str());
}

bool DataStore::SaveText(const std::string& path, bool atomic) const {
    const std::string text = SerializeText();
    std::vector<uint8_t> bytes(text.begin(), text.end());
    return WriteBytesToFile(path, bytes, atomic);
}

// ------------------------------------------------------------
// JSON interchange
// ------------------------------------------------------------
std::string DataStore::ToJson(bool pretty) const {
    struct EntryCopy {
        std::string key;
        DataType type;
        std::vector<uint8_t> value;
    };
    std::vector<EntryCopy> items;
    {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        items.reserve(m_liveCount);
        for (const auto& e : m_entries) {
            if (e.type == (uint8_t)DataType::Null) continue;
            EntryCopy c;
            c.key.assign((const char*)m_arena.data() + e.keyOffset, e.keyLength);
            c.type = (DataType)e.type;
            c.value.assign(m_arena.data() + e.valueOffset,
                           m_arena.data() + e.valueOffset + e.valueSize);
            items.push_back(std::move(c));
        }
    }

    struct Node {
        std::map<std::string, Node> children;
        std::string literal; // encoded JSON literal of this leaf
        bool hasValue = false;
    };
    Node root;
    for (const auto& it : items) {
        DataView v;
        v.type = it.type;
        v.data = it.value.data();
        v.size = it.value.size();
        if (it.type == DataType::String && v.size > 0) --v.size;
        std::string literal;
        switch (it.type) {
        case DataType::Bool:   literal = v.AsBool() ? "true" : "false"; break;
        case DataType::Int32:  literal = std::to_string(v.AsInt32()); break;
        case DataType::UInt32: literal = std::to_string(v.AsUInt32()); break;
        case DataType::Int64:  literal = std::to_string(v.AsInt64()); break;
        case DataType::UInt64: literal = std::to_string(v.AsUInt64()); break;
        case DataType::Float:  literal = FormatDouble(v.AsFloat(), kFloatSignificantDigits); break;
        case DataType::Double: literal = FormatDouble(v.AsDouble(), kDoubleSignificantDigits); break;
        case DataType::String: JsonParser::Escape(literal, v.AsString()); break;
        case DataType::Blob: {
            literal = std::string("{\"") + kJsonBlobKey + "\":\"";
            const uint8_t* b = (const uint8_t*)it.value.data();
            for (size_t i = 0; i < it.value.size(); ++i) {
                literal.push_back(kHexDigits[b[i] >> 4]);
                literal.push_back(kHexDigits[b[i] & 0xF]);
            }
            literal += "\"}";
            break;
        }
        default: continue;
        }

        Node* node = &root;
        size_t start = 0;
        while (true) {
            const size_t dot = it.key.find('.', start);
            const std::string part = it.key.substr(start, dot == std::string::npos
                                                              ? std::string::npos
                                                              : dot - start);
            if (part.empty()) break;
            node = &node->children[part];
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        if (!node->children.empty()) node = &node->children["@value"];
        node->literal = literal;
        node->hasValue = true;
    }

    std::string out;
    std::function<void(const Node&, int)> write = [&](const Node& node, int depth) {
        if (node.children.empty()) {
            out += node.literal;
            return;
        }
        const std::string pad = pretty
            ? std::string((size_t)(depth + 1) * kJsonIndentSpaces, ' ') : std::string();
        const std::string closePad = pretty
            ? std::string((size_t)depth * kJsonIndentSpaces, ' ') : std::string();
        out += pretty ? "{\n" : "{";
        bool first = true;
        for (const auto& kv : node.children) {
            if (!first) out += pretty ? ",\n" : ",";
            first = false;
            out += pad;
            JsonParser::Escape(out, kv.first);
            out += pretty ? ": " : ":";
            write(kv.second, depth + 1);
        }
        out += pretty ? ("\n" + closePad + "}") : "}";
    };
    write(root, 0);
    return out;
}

bool DataStore::FromJson(const std::string& json) {
    JsonParser p(json);
    DataStore tmp;

    std::function<bool(const std::string&)> parseObject = [&](const std::string& prefix) -> bool {
        if (!p.Eat('{')) return false;
        if (p.Eat('}')) return true;
        for (;;) {
            std::string key;
            if (!p.ParseString(key)) return false;
            if (!p.Eat(':')) return false;
            p.SkipWs();
            std::string full = prefix + key;
            if (key == kJsonValueKey && !prefix.empty()) {
                // Resolves a key that is both a value and an object prefix.
                full = prefix.substr(0, prefix.size() - 1);
            }
            if (p.i < p.s.size() && p.s[p.i] == '{') {
                if (!parseObject(full + ".")) return false;
            } else if (p.i < p.s.size() && p.s[p.i] == '[') {
                if (!p.SkipValue()) return false;
            } else if (p.i < p.s.size() && p.s[p.i] == '"') {
                std::string value;
                if (!p.ParseString(value)) return false;
                if (key == kJsonBlobKey) {
                    if (value.size() % 2 != 0) return false;
                    std::vector<uint8_t> bytes;
                    bytes.reserve(value.size() / 2);
                    for (size_t i = 0; i < value.size(); i += 2) {
                        int hi = HexVal(value[i]), lo = HexVal(value[i + 1]);
                        if (hi < 0 || lo < 0) return false;
                        bytes.push_back((uint8_t)((hi << 4) | lo));
                    }
                    std::string parent = prefix;
                    if (!parent.empty() && parent.back() == '.') parent.pop_back();
                    tmp.Set(parent.c_str(), bytes.data(), bytes.size());
                } else {
                    tmp.Set(full.c_str(), value);
                }
            } else if (p.s.compare(p.i, kTrueTokenLength, "true") == 0) {
                p.i += kTrueTokenLength;
                tmp.Set(full.c_str(), true);
            } else if (p.s.compare(p.i, kFalseTokenLength, "false") == 0) {
                p.i += kFalseTokenLength;
                tmp.Set(full.c_str(), false);
            } else if (p.s.compare(p.i, kNullTokenLength, "null") == 0) {
                p.i += kNullTokenLength;
            } else {
                std::string num;
                if (!p.ParseNumber(num)) return false;
                const bool isFloat = num.find('.') != std::string::npos ||
                                     num.find('e') != std::string::npos ||
                                     num.find('E') != std::string::npos;
                if (isFloat) {
                    tmp.Set(full.c_str(), std::stod(num));
                } else if (!num.empty() && num[0] == '-') {
                    const long long v = std::stoll(num);
                    if (v >= INT32_MIN && v <= INT32_MAX) tmp.Set(full.c_str(), (int32_t)v);
                    else tmp.Set(full.c_str(), (int64_t)v);
                } else {
                    const unsigned long long v = std::stoull(num);
                    if (v <= kMaxInt32AsUnsigned) tmp.Set(full.c_str(), (int32_t)v);
                    else tmp.Set(full.c_str(), (uint64_t)v);
                }
            }
            p.SkipWs();
            if (p.Eat(',')) continue;
            return p.Eat('}');
        }
    };

    if (!parseObject(std::string())) return false;
    p.SkipWs();
    if (p.i != json.size()) return false;
    ReplaceFrom(tmp.m_liveCount, tmp.m_entries.data(), tmp.m_arena.data(), tmp.m_arena.size());
    return true;
}

bool DataStore::SaveJson(const std::string& path, bool pretty) const {
    const std::string text = ToJson(pretty);
    return WriteBytesToFile(path, std::vector<uint8_t>(text.begin(), text.end()), true);
}

bool DataStore::LoadJson(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    return FromJson(ss.str());
}

bool DataStore::ReloadIfChanged(const std::string& path) {
    const uint64_t stamp = FileStamp(path);
    if (stamp == 0) return false;
    {
        std::lock_guard<std::mutex> lock(m_watchMutex);
        auto it = m_fileStamps.find(path);
        if (it == m_fileStamps.end()) {
            // First observation becomes the baseline. The file was already loaded
            // by the caller; reloading here would cause a needless main-thread stall.
            m_fileStamps[path] = stamp;
            return false;
        }
        if (it->second == stamp) return false;
    }
    constexpr const char* kBinaryExtensions[] = { ".dat", ".bin" };
    constexpr size_t kExtensionLength = 4;
    const bool isBinary = path.size() > kExtensionLength &&
        std::any_of(std::begin(kBinaryExtensions), std::end(kBinaryExtensions),
                    [&](const char* ext) {
                        return path.compare(path.size() - kExtensionLength,
                                            kExtensionLength, ext) == 0;
                    });
    const bool ok = isBinary ? LoadBinary(path) : LoadText(path);
    if (ok) {
        std::lock_guard<std::mutex> lock(m_watchMutex);
        m_fileStamps[path] = stamp;
    }
    return ok;
}

// ------------------------------------------------------------
// Async save
// ------------------------------------------------------------
void DataStore::EnqueueSave(const std::string& path, std::function<std::vector<uint8_t>()> makeBytes, bool atomic) {
    {
        std::lock_guard<std::mutex> lock(m_asyncMutex);
        if (!m_asyncThread.joinable()) {
            m_asyncStop = false;
            m_asyncThread = std::thread(&DataStore::WorkerLoop, this);
        }
        // Coalesce: keep only the latest pending job for the same path.
        bool replaced = false;
        for (auto& job : m_asyncQueue) {
            if (job.path == path) {
                job.makeBytes = std::move(makeBytes);
                job.atomic = atomic;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            SaveJob job;
            job.path = path;
            job.makeBytes = std::move(makeBytes);
            job.atomic = atomic;
            m_asyncQueue.push_back(std::move(job));
        }
    }
    m_asyncCv.notify_one();
}

void DataStore::SaveBinaryAsync(const std::string& path, bool atomic, bool compress) {
    EnqueueSave(path, [this, compress]() { return MakeBinarySnapshot(compress); }, atomic);
}

void DataStore::SaveTextAsync(const std::string& path, bool atomic) {
    EnqueueSave(path, [this]() {
        const std::string text = SerializeText();
        return std::vector<uint8_t>(text.begin(), text.end());
    }, atomic);
}

void DataStore::SaveJsonAsync(const std::string& path, bool pretty, bool atomic) {
    EnqueueSave(path, [this, pretty]() {
        const std::string text = ToJson(pretty);
        return std::vector<uint8_t>(text.begin(), text.end());
    }, atomic);
}

void DataStore::FlushAsync() {
    std::unique_lock<std::mutex> lock(m_asyncMutex);
    m_asyncCv.wait(lock, [this]() { return m_asyncQueue.empty() && !m_asyncBusy; });
}

void DataStore::WorkerLoop() {
    for (;;) {
        SaveJob job;
        {
            std::unique_lock<std::mutex> lock(m_asyncMutex);
            m_asyncCv.wait(lock, [this]() { return m_asyncStop || !m_asyncQueue.empty(); });
            if (m_asyncQueue.empty()) {
                if (m_asyncStop) return;
                continue;
            }
            job = std::move(m_asyncQueue.front());
            m_asyncQueue.erase(m_asyncQueue.begin());
            m_asyncBusy = true;
        }
        std::vector<uint8_t> bytes;
        if (job.makeBytes) {
            bytes = job.makeBytes();
        } else {
            bytes = std::move(job.bytes);
        }
        WriteBytesToFile(job.path, bytes, job.atomic);
        {
            std::lock_guard<std::mutex> lock(m_asyncMutex);
            m_asyncBusy = false;
        }
        m_asyncCv.notify_all();
    }
}

// ------------------------------------------------------------
// Transactions
// ------------------------------------------------------------
bool DataStore::BeginTransaction() {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    if (m_inTransaction) return false;
    m_txSnapshot.entries = m_entries;
    m_txSnapshot.arena = m_arena;
    m_inTransaction = true;
    return true;
}

bool DataStore::CommitTransaction() {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    if (!m_inTransaction) return false;
    m_txSnapshot.entries.clear();
    m_txSnapshot.arena.clear();
    m_inTransaction = false;
    return true;
}

bool DataStore::RollbackTransaction() {
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    if (!m_inTransaction) return false;
    m_entries = std::move(m_txSnapshot.entries);
    m_arena = std::move(m_txSnapshot.arena);
    RebuildIndex();
    m_inTransaction = false;
    m_dirty = true;
    return true;
}

bool DataStore::InTransaction() const {
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    return m_inTransaction;
}

} // namespace lightfeather
