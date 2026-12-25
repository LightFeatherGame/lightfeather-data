#include "lightfeather_data.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

using namespace lightfeather;
using Clock = std::chrono::steady_clock;

static double Ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

int main() {
    // 1) Correctness: types, numeric conversion, defaults, erase, compact
    DataStore defs;
    defs.Set("video.vsync", true);
    defs.Set("video.width", 1280);
    defs.Set("player.name", std::string("Default"));

    DataStore cfg;
    cfg.SetDefaults(&defs);
    assert(cfg.GetBool("video.vsync") == true);
    assert(cfg.GetInt32("video.width") == 1280);
    assert(cfg.GetString("player.name") == "Default");
    assert(!cfg.HasOwn("video.width"));
    assert(cfg.Has("video.width"));

    cfg.Set("video.width", 1920);
    assert(cfg.GetInt32("video.width") == 1920);
    assert(cfg.GetFloat("video.width", 0.0f) == 1920.0f);
    cfg.Set("player.score", (uint64_t)9876543210ULL);
    assert(cfg.GetUInt64("player.score") == 9876543210ULL);
    cfg.Set("player.damage", 123.5f);
    assert(cfg.GetDouble("player.damage") == 123.5);
    const uint8_t blob[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
    cfg.Set("net.token", blob, sizeof(blob));
    uint8_t out[8] = {};
    assert(cfg.GetBlob("net.token", out, sizeof(out)) == 4);
    assert(std::memcmp(out, blob, 4) == 0);
    cfg.Set("player.name", std::string("Pilot \"A\"\n\t\\"));
    assert(cfg.GetString("player.name") == "Pilot \"A\"\n\t\\");

    // 2) Transactions
    const uint32_t beforeCrc = cfg.Checksum();
    assert(cfg.BeginTransaction());
    cfg.Set("video.width", 640);
    cfg.Erase("player.score");
    assert(cfg.GetInt32("video.width") == 640);
    assert(cfg.RollbackTransaction());
    assert(cfg.GetInt32("video.width") == 1920);
    assert(cfg.GetUInt64("player.score") == 9876543210ULL);
    assert(cfg.Checksum() == beforeCrc);

    assert(cfg.BeginTransaction());
    cfg.Set("tx.check", 7);
    assert(cfg.CommitTransaction());
    assert(cfg.GetInt32("tx.check") == 7);

    // 3) Binary + text roundtrip
    const std::vector<uint8_t> bin = cfg.SerializeBinary();
    DataStore restored;
    assert(restored.DeserializeBinary(bin.data(), bin.size()));
    assert(restored.Checksum() == cfg.Checksum());
    assert(restored.GetString("player.name") == "Pilot \"A\"\n\t\\");
    assert(restored.GetUInt64("player.score") == 9876543210ULL);
    assert(restored.GetUInt32("video.width") == 1920u);
    // Corruption detection
    std::vector<uint8_t> bad = bin;
    bad[bin.size() - 1] ^= 0x01;
    assert(!restored.DeserializeBinary(bad.data(), bad.size()));

    const std::string text = cfg.SerializeText();
    DataStore fromText;
    assert(fromText.DeserializeText(text));
    assert(fromText.Checksum() == cfg.Checksum());
    assert(fromText.SerializeText() == text);

    // 4) v0.2: compressed binary, JSON, merge, keys, stats, reload
    const std::vector<uint8_t> compressed = [&] {
        DataStore c;
        c.Set("pad.zeros", std::string(4096, '\0'));
        assert(c.SaveBinary("lightfeather_data_test_compressed.dat", true, true));
        DataStore back;
        assert(back.LoadBinary("lightfeather_data_test_compressed.dat"));
        assert(back.GetString("pad.zeros") == std::string(4096, '\0'));
        std::ifstream raw("lightfeather_data_test_compressed.dat", std::ios::binary | std::ios::ate);
        return std::vector<uint8_t>((size_t)raw.tellg());
    }();
    assert(compressed.size() < 600); // 4 KiB of zeros compressed heavily

    const std::string json = cfg.ToJson(true);
    DataStore fromJson;
    assert(fromJson.FromJson(json));
    assert(fromJson.GetInt32("video.width") == 1920);
    assert(fromJson.GetDouble("player.damage") == 123.5);
    assert(!fromJson.Has("video.vsync")); // defaults are not serialized
    assert(fromJson.GetString("player.name") == cfg.GetString("player.name"));
    assert(fromJson.GetUInt64("player.score") == 9876543210ULL);
    uint8_t jsonBlob[8] = {};
    assert(fromJson.GetBlob("net.token", jsonBlob, sizeof(jsonBlob)) == 4);
    assert(std::memcmp(jsonBlob, blob, 4) == 0);

    DataStore extra;
    extra.Set("video.width", 800);
    extra.Set("audio.volume", 0.75f);
    extra.Set("player.name", std::string("Merged"));
    cfg.Merge(extra, false); // no overwrite
    assert(cfg.GetInt32("video.width") == 1920);
    assert(cfg.GetFloat("audio.volume") == 0.75f);
    cfg.Merge(extra, true);
    assert(cfg.GetInt32("video.width") == 800);

    auto videoKeys = cfg.Keys("video.");
    assert(videoKeys.size() == 1); // video.width (vsync lives in defaults)
    assert(cfg.Count("player.") == 3);
    const auto stats = cfg.GetStats();
    assert(stats.entries == cfg.Size());
    assert(stats.tableSlots >= stats.entries);
    assert(stats.loadFactor > 0.0f && stats.loadFactor < 0.75f);

    assert(cfg.SaveText("lightfeather_data_watch.cfg", true));
    DataStore watcher = cfg;
    assert(watcher.ReloadIfChanged("lightfeather_data_watch.cfg")); // first call loads
    assert(!watcher.ReloadIfChanged("lightfeather_data_watch.cfg")); // unchanged

    // 5) File save/load + async
    assert(cfg.SaveBinary("lightfeather_data_test.dat", true));
    DataStore fromFile;
    assert(fromFile.LoadBinary("lightfeather_data_test.dat"));
    assert(fromFile.Checksum() == cfg.Checksum());
    assert(cfg.SaveText("lightfeather_data_test.ini", true));
    DataStore fromIni;
    assert(fromIni.LoadText("lightfeather_data_test.ini"));
    assert(fromIni.Checksum() == cfg.Checksum());
    cfg.SaveBinaryAsync("lightfeather_data_test_async.dat");
    cfg.FlushAsync();
    DataStore fromAsync;
    assert(fromAsync.LoadBinary("lightfeather_data_test_async.dat"));

    // 5) Performance benchmark: 100k writes / 100k reads / serialize
    DataStore bench(1 << 20, 1 << 17);
    constexpr int N = 100000;
    auto t0 = Clock::now();
    for (int i = 0; i < N; ++i) {
        char k[32];
        std::snprintf(k, sizeof(k), "cfg.item.%d", i);
        bench.Set(k, (int32_t)(i * 3));
    }
    auto t1 = Clock::now();
    int64_t sum = 0;
    for (int i = 0; i < N; ++i) {
        char k[32];
        std::snprintf(k, sizeof(k), "cfg.item.%d", i);
        sum += bench.GetInt32(k);
    }
    auto t2 = Clock::now();
    auto bytes = bench.SerializeBinary();
    auto t3 = Clock::now();
    DataStore copy;
    assert(copy.DeserializeBinary(bytes.data(), bytes.size()));
    auto t4 = Clock::now();
    assert(sum == (int64_t)N * (N - 1) * 3 / 2);
    assert(copy.Checksum() == bench.Checksum());

    std::cout << "lightfeather-data v1.0.0 self-test OK\n";
    std::cout << "  set " << N << ": " << Ms(t0, t1) << " ms (" << (N / Ms(t0, t1)) << " K ops/s)\n";
    std::cout << "  get " << N << ": " << Ms(t1, t2) << " ms (" << (N / Ms(t1, t2)) << " K ops/s)\n";
    std::cout << "  serialize: " << Ms(t2, t3) << " ms (" << bytes.size() << " bytes)\n";
    std::cout << "  deserialize: " << Ms(t3, t4) << " ms\n";
    std::cout << "  CRC32C(" << bytes.size() << " bytes) = " << std::hex << bench.Checksum() << std::dec << "\n";
    return 0;
}
