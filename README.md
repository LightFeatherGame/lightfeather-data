# LightFeather Data
> **Версия 1.0.0** · [CHANGELOG](CHANGELOG.md) · [Лицензия MIT](LICENSE) · [Релизы](https://github.com/LightFeatherGame/lightfeather-data/releases)

[![Build](https://github.com/LightFeatherGame/lightfeather-data/actions/workflows/build.yml/badge.svg)](https://github.com/LightFeatherGame/lightfeather-data/actions/workflows/build.yml)

Высокопроизводительная C++17 библиотека типизированного хранения данных для конфигов, настроек, сохранений и игрового кэша. Часть экосистемы **LightFeather Engine**.

## Почему быстро
- **Один непрерывный arena-буфер** для всех ключей и значений: ноль аллокаций на запись после прогрева, отличная локальность кэша.
- **Open-addressing хеш-таблица** (FNV-1a, линейное пробирование, tombstone + рехеш при 70% заполнения) и фиксированные 16-байтные дескрипторы записей.
- **CRC32C (Castagnoli)** с аппаратным ускорением SSE4.2 (`_mm_crc32_u64`) и программным fallback — целостность файла почти бесплатно.
- **Атомарная запись**: temp-файл → `FlushFileBuffers` → `MoveFileExW(MOVEFILE_REPLACE_EXISTING)`, конфиг не повреждается при сбое.
- **Асинхронное сохранение** (`SaveBinaryAsync`, `SaveTextAsync`, `SaveJsonAsync`) — снимок состояния пишется в фоновом потоке, не блокируя игровой цикл; `FlushAsync()` и деструктор дожидаются очереди.
- **Concurrent readers**: `std::shared_mutex` (параллельное чтение, эксклюзивная запись).

## Возможности
- Типы: `bool`, `int32`, `uint32`, `int64`, `uint64`, `float`, `double`, `string`, `blob`; числовые геттеры конвертируют между типами
- Слои defaults: `SetDefaults(&defaults)` — fallback к базовым настройкам без копирования
- Транзакции: `BeginTransaction` / `CommitTransaction` / `RollbackTransaction`
- `Compact()` — освобождение мёртвых байтов после перезаписей/удалений
- `Checksum()`, `IsDirty()` / `MarkClean()`, `ForEach(fn)`, `Size()`, `LiveBytes()`, `ArenaBytes()`
- **Обход и слияние**: `Keys(prefix)`, `Count(prefix)`, `Merge(other, overwrite)`
- **Статистика**: `GetStats()` — entries, tombstones, table slots, arena, load factor
- **JSON-обмен**: `ToJson` / `FromJson` / `SaveJson` / `LoadJson` (вложенные объекты из точечных ключей, blob как `{"$blob":"hex"}`)
- **Hot-reload**: `ReloadIfChanged(path)` перечитывает файл только при изменении mtime
- **Сжатие**: `SaveBinary(path, atomic, compress = true)` — PackBits RLE поверх заголовка (флаг в header), прозрачно читается `LoadBinary`
- Три формата: компактный бинарный (`CDAT` v1, опционально сжатый), читаемый текстовый INI-подобный конфиг и JSON

## Быстрый старт
```cpp
#include "lightfeather_data.h"
using namespace lightfeather;

DataStore cfg;
cfg.Set("video.width", 1920);
cfg.Set("video.height", 1080);
cfg.Set("video.vsync", true);
cfg.Set("player.name", std::string("Pilot"));
cfg.SaveText("config.ini");

int width = cfg.GetInt32("video.width", 1280);
bool vsync = cfg.GetBool("video.vsync");
std::string name = cfg.GetString("player.name", "Unknown");

// Асинхронный снимок (не блокирует кадр)
cfg.SaveBinaryAsync("save.dat");
```

## Форматы

### Бинарный (`SaveBinary` / `LoadBinary`)
```
Header (32 bytes):
  u32 magic = 'CDAT' | u16 version = 1 | u16 flags
  u32 entryCount        | u32 arenaSize
  u32 crc32c            | u32 reserved[3]
Entry[entryCount] (16 bytes each): u32 keyOffset, u32 valueOffset,
  u32 valueSize, u16 keyLen, u8 type, u8 reserved
arena[arenaSize]: ключи и значения подряд
```
CRC32C считается по всем байтам после заголовка. При загрузке проверяются magic, версия, размеры, CRC и границы всех смещений. Все числовые параметры формата, хеш-таблицы, RLE, CRC и сериализации вынесены в именованные `constexpr`-константы в начале `src/lightfeather_data.cpp`.

Если установлен флаг `1` (bit 0) в `flags`, данные после заголовка сжаты PackBits RLE; `entryCount`/`arenaSize` описывают распакованный размер, CRC считается по хранимым (сжатым) байтам. Формат читается прозрачно.

### JSON (`SaveJson` / `LoadJson`)
```json
{
  "video": { "width": 1920, "vsync": true },
  "player": { "name": "Pilot", "sensitivity": 1.5 },
  "net": { "token": { "$blob": "deadbeef" } }
}
```
Точечные ключи разворачиваются во вложенные объекты. Если ключ одновременно является значением и префиксом (`a` и `a.b`), значение пишется в `"@value"`. Blob кодируется как `{"$blob":"hex"}`. Числа без точки загружаются как целые (с выбором `int32`/`int64`/`uint64`), с точкой/экспонентой — как `double`.

## Hot-reload
```cpp
if (cfg.ReloadIfChanged("config.ini")) {
    ApplySettings(cfg); // файл изменился на диске
}
```
Используется mtime файла; `.dat`/`.bin` читаются как бинарные, остальные расширения — как текст.

### Текстовый (`SaveText` / `LoadText`)
```ini
# LightFeather Data config v1
video.width=1920
video.vsync=true
[player]
name="Pilot"
sensitivity=1.5f
```
Поддерживаются секции `[name]`, комментарии `#`, кавычки с экранированием, hex-blob `0x...`, суффиксы типов (`u`, `L`, `UL`, `f`), а также обычные числа и строки без кавычек. Круговая запись/чтение сохраняет точный тип значения.

## Сборка
```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
```
