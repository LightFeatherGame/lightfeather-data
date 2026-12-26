#pragma once
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// ------------------------------------------------------------
// LightFeather Data v1.0.0 — high-performance typed key-value store
// for game configs, settings, saves and cached data.
//
// Design:
//  * All keys and values live in one contiguous byte arena
//    (zero per-entry heap allocations, cache-friendly linear scans).
//  * Open-addressing hash index (FNV-1a) with tombstones and rehashing.
//  * Fixed-size 16-byte entry descriptors.
//  * CRC32C (Castagnoli) checksum with SSE4.2 hardware acceleration.
//  * Compact binary format: header + descriptors + arena, atomic save
//    via temp file + FlushFileBuffers + MoveFileExW.
//  * Human-readable INI-style text format with lossless typed literals.
//  * Concurrent readers (std::shared_mutex), transactions, async save,
//    defaults layering, compaction.
// ------------------------------------------------------------
namespace lightfeather {

inline constexpr const char* kDataVersion = "1.1.0";

enum class DataType : uint8_t {
    Null = 0,
    Bool = 1,
    Int32 = 2,
    UInt32 = 3,
    Int64 = 4,
    UInt64 = 5,
    Float = 6,
    Double = 7,
    String = 8,
    Blob = 9
};

const char* DataTypeName(DataType type);

// Lightweight read-only view of one stored value (pointers into the arena).
struct DataView {
    const char* key = nullptr;
    uint32_t keyLength = 0;
    DataType type = DataType::Null;
    const void* data = nullptr;
    size_t size = 0; // payload bytes; for String, excludes the trailing '\0'

    bool IsNull() const { return type == DataType::Null; }
    bool IsNumeric() const {
        return type >= DataType::Bool && type <= DataType::Double;
    }

    bool AsBool(bool fallback = false) const;
    int32_t AsInt32(int32_t fallback = 0) const;
    uint32_t AsUInt32(uint32_t fallback = 0) const;
    int64_t AsInt64(int64_t fallback = 0) const;
    uint64_t AsUInt64(uint64_t fallback = 0) const;
    float AsFloat(float fallback = 0.0f) const;
    double AsDouble(double fallback = 0.0) const;
    // Returns nullptr if type is not String; otherwise NUL-terminated.
    const char* AsCString(const char* fallback = "") const;
    std::string AsString(const char* fallback = "") const;
};

// Non-copyable, movable store of typed values.
class DataStore {
public:
    DataStore();
    explicit DataStore(size_t initialArenaBytes, size_t initialCapacity = 64);
    ~DataStore();

    DataStore(const DataStore& other);
    DataStore& operator=(const DataStore& other);
    DataStore(DataStore&& other) noexcept;
    DataStore& operator=(DataStore&& other) noexcept;

    // --- Typed setters (return false on invalid key) ---
    bool Set(const char* key, bool value);
    bool Set(const char* key, int32_t value);
    bool Set(const char* key, uint32_t value);
    bool Set(const char* key, int64_t value);
    bool Set(const char* key, uint64_t value);
    bool Set(const char* key, float value);
    bool Set(const char* key, double value);
    bool Set(const char* key, const char* value);
    bool Set(const char* key, const std::string& value);
    bool Set(const char* key, const void* blob, size_t bytes);

    // --- Typed getters (numeric values convert across numeric types) ---
    bool GetBool(const char* key, bool fallback = false) const;
    int32_t GetInt32(const char* key, int32_t fallback = 0) const;
    uint32_t GetUInt32(const char* key, uint32_t fallback = 0) const;
    int64_t GetInt64(const char* key, int64_t fallback = 0) const;
    uint64_t GetUInt64(const char* key, uint64_t fallback = 0) const;
    float GetFloat(const char* key, float fallback = 0.0f) const;
    double GetDouble(const char* key, double fallback = 0.0) const;
    // Pointer into the arena: valid until the next mutating call.
    const char* GetCString(const char* key, const char* fallback = "") const;
    std::string GetString(const char* key, const char* fallback = "") const;
    size_t GetBlob(const char* key, void* out, size_t maxBytes) const;

    DataType TypeOf(const char* key) const;
    bool Has(const char* key) const;    // includes defaults
    bool HasOwn(const char* key) const; // this store only
    bool Erase(const char* key);
    void Clear();
    // Reclaims dead bytes left by overwrites/erases.
    void Compact();

    size_t Size() const;       // own entries
    bool Empty() const { return Size() == 0; }
    size_t ArenaBytes() const; // current arena capacity
    size_t LiveBytes() const;  // bytes used by live entries
    void Reserve(size_t entries);
    size_t ErasePrefix(const char* prefix);
    bool Rename(const char* oldKey, const char* newKey);
    bool SetView(const char* key, const DataView& view);
    bool IsDirty() const;
    void MarkClean();
    uint32_t Checksum() const; // CRC32C over live entries in canonical order

    // Sorted list of own keys, optionally filtered by prefix ("video.").
    std::vector<std::string> Keys(const char* prefix = nullptr) const;
    size_t Count(const char* prefix = nullptr) const;
    // Copies all entries of `other` into this store (defaults are not copied).
    void Merge(const DataStore& other, bool overwrite = true);

    struct Stats {
        size_t entries = 0;
        size_t tombstones = 0;
        size_t tableSlots = 0;
        size_t arenaCapacity = 0;
        size_t arenaUsed = 0;
        float loadFactor = 0.0f;
    };
    Stats GetStats() const;

    // Visits every own entry: fn(DataView). Do not mutate the store inside fn.
    template <class F>
    void ForEach(F&& fn) const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        for (const auto& e : m_entries) {
            if (e.type == (uint8_t)DataType::Null) continue;
            fn(MakeView(e));
        }
    }

    // --- Defaults layering (fallback store must outlive this store) ---
    void SetDefaults(const DataStore* defaults);
    const DataStore* Defaults() const { return m_defaults; }

    // --- Binary format (magic 'CDAT', version 1) ---
    std::vector<uint8_t> SerializeBinary() const;
    bool DeserializeBinary(const void* data, size_t size);
    bool LoadBinary(const std::string& path);
    bool SaveBinary(const std::string& path, bool atomic = true, bool compress = false) const;

    // --- Human-readable config format ---
    std::string SerializeText() const;
    bool DeserializeText(const std::string& text);
    bool LoadText(const std::string& path);
    bool SaveText(const std::string& path, bool atomic = true) const;

    // --- JSON interchange (nested objects from dotted keys) ---
    std::string ToJson(bool pretty = true) const;
    bool FromJson(const std::string& json);
    bool SaveJson(const std::string& path, bool pretty = true) const;
    bool LoadJson(const std::string& path);

    // Reloads the file if its modification time changed since the last call.
    // Uses the binary format for ".dat"/".bin", text otherwise. Returns true when reloaded.
    bool ReloadIfChanged(const std::string& path);

    // --- Non-blocking save on a background worker ---
    // Snapshots the current state at call time; destructor flushes all pending jobs.
    void SaveBinaryAsync(const std::string& path, bool atomic = true, bool compress = false);
    void SaveTextAsync(const std::string& path, bool atomic = true);
    void SaveJsonAsync(const std::string& path, bool pretty = true, bool atomic = true);
    void FlushAsync();

    // --- Transactions (snapshot + rollback, not nested) ---
    bool BeginTransaction();
    bool CommitTransaction();
    bool RollbackTransaction();
    bool InTransaction() const;

    // CRC32C (Castagnoli, reflected 0x82F63B78), SSE4.2 accelerated if available.
    static uint32_t Crc32c(const void* data, size_t size, uint32_t seed = 0xFFFFFFFFu);

private:
#pragma pack(push, 1)
    struct Entry {
        uint32_t keyOffset = 0;
        uint32_t valueOffset = 0;
        uint32_t valueSize = 0;
        uint16_t keyLength = 0;
        uint8_t type = (uint8_t)DataType::Null;
        uint8_t reserved = 0;
    }; // 16 bytes
    struct BinaryHeader {
        uint32_t magic = 0x54414443u; // "CDAT"
        uint16_t version = 1;
        uint16_t flags = 0;
        uint32_t entryCount = 0;
        uint32_t arenaSize = 0;
        uint32_t checksum = 0;
        uint32_t reserved[3] = {};
    }; // 32 bytes
#pragma pack(pop)

    struct Snapshot {
        std::vector<Entry> entries;
        std::vector<uint8_t> arena;
    };

    static_assert(sizeof(Entry) == 16, "Entry must be 16 bytes");
    static_assert(sizeof(BinaryHeader) == 32, "BinaryHeader must be 32 bytes");

    bool SetRaw(const char* key, size_t keyLen, DataType type,
                const void* payload, size_t payloadSize);
    const Entry* FindOwn(const char* key, size_t keyLen) const;
    DataView FindEffective(const char* key) const;
    DataView MakeView(const Entry& e) const;
    size_t Probe(const char* key, size_t keyLen, bool& found) const;
    void Rehash(size_t newCapacity);
    void RebuildIndex();
    size_t AppendArena(const void* data, size_t bytes);
    void EnsureArena(size_t bytes);
    static uint32_t HashKey(const char* key, size_t len);
    bool KeyEquals(const Entry& e, const char* key, size_t len) const;
    void ReplaceFrom(size_t entryCount, const Entry* entries,
                     const uint8_t* arena, size_t arenaSize);
    std::vector<uint8_t> MakeBinarySnapshot(bool compress) const;
    void EnqueueSave(const std::string& path, std::function<std::vector<uint8_t>()> makeBytes, bool atomic);
    void WorkerLoop();

    mutable std::shared_mutex m_mutex;
    std::vector<Entry> m_entries;
    std::vector<int32_t> m_table; // -1 empty, -2 tombstone, >=0 index into m_entries
    size_t m_liveCount = 0;
    size_t m_tombstones = 0;
    std::vector<uint8_t> m_arena;
    bool m_dirty = false;
    const DataStore* m_defaults = nullptr;

    // Transaction state (guarded by m_mutex)
    bool m_inTransaction = false;
    Snapshot m_txSnapshot;

    // Async save worker state
    struct SaveJob {
        std::string path;
        std::vector<uint8_t> bytes;
        std::function<std::vector<uint8_t>()> makeBytes;
        bool atomic = true;
    };
    mutable std::mutex m_watchMutex;
    std::unordered_map<std::string, uint64_t> m_fileStamps;
    std::mutex m_asyncMutex;
    std::condition_variable m_asyncCv;
    std::vector<SaveJob> m_asyncQueue;
    bool m_asyncBusy = false;
    bool m_asyncStop = false;
    std::thread m_asyncThread;
};

} // namespace lightfeather
