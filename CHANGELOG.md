# Changelog

All notable changes to this project are documented in this file.
Format based on [Keep a Changelog](https://keepachangelog.com/ru/1.1.0/),
versioning follows [Semantic Versioning](https://semver.org/lang/ru/).

## [1.1.0] - 2026-12-26

### Added
- `Reserve(entries)` to pre-size the hash table.
- `Empty()`, `ErasePrefix(prefix)`, `Rename(oldKey,newKey)`, `SetView(key, DataView)` helpers.

### Changed
- `kDataVersion` updated to 1.1.0.

## [1.0.0] - 2026-12-24

### Р”РѕР±Р°РІР»РµРЅРѕ
- РўРёРїРёР·РёСЂРѕРІР°РЅРЅРѕРµ С…СЂР°РЅРёР»РёС‰Рµ РЅР° РѕРґРЅРѕРј РЅРµРїСЂРµСЂС‹РІРЅРѕРј arena-Р±СѓС„РµСЂРµ, open-addressing С…РµС€-РёРЅРґРµРєСЃ (FNV-1a), 16-Р±Р°Р№С‚РЅС‹Рµ РґРµСЃРєСЂРёРїС‚РѕСЂС‹ Рё CRC32C (SSE4.2 + РїСЂРѕРіСЂР°РјРјРЅС‹Р№ fallback).
- РђС‚РѕРјР°СЂРЅР°СЏ Р·Р°РїРёСЃСЊ (temp в†’ FlushFileBuffers в†’ MoveFileExW), С‚СЂР°РЅР·Р°РєС†РёРё, СЃР»РѕРё defaults, `Compact()`, concurrent readers (`std::shared_mutex`).
- РўСЂРё С„РѕСЂРјР°С‚Р°: Р±РёРЅР°СЂРЅС‹Р№ `CDAT` v1 (РѕРїС†РёРѕРЅР°Р»СЊРЅРѕ PackBits RLE), С‡РёС‚Р°РµРјС‹Р№ С‚РµРєСЃС‚РѕРІС‹Р№ INI-РїРѕРґРѕР±РЅС‹Р№ РєРѕРЅС„РёРі Рё JSON-РѕР±РјРµРЅ.
- РђСЃРёРЅС…СЂРѕРЅРЅС‹Рµ СЃРѕС…СЂР°РЅРµРЅРёСЏ, `Keys`/`Merge`/`GetStats`, hot-reload РїРѕ mtime.

### РР·РјРµРЅРµРЅРѕ
- РљРѕРЅСЃС‚Р°РЅС‚С‹ С„РѕСЂРјР°С‚Р°, С…РµС€Р°, CRC Рё РєРѕРґРµРєРѕРІ РІС‹РЅРµСЃРµРЅС‹ РІ РёРјРµРЅРѕРІР°РЅРЅС‹Рµ `constexpr`; С‚РµСЃС‚РѕРІС‹Рµ Р°СЂС‚РµС„Р°РєС‚С‹ РґРѕР±Р°РІР»РµРЅС‹ РІ `.gitignore`.
- Р•РґРёРЅР°СЏ РІРµСЂСЃРёСЏ `1.0.0` РІ РєРѕРґРµ, CMake Рё РґРѕРєСѓРјРµРЅС‚Р°С†РёРё (РІРµСЂСЃРёСЏ Р±РёРЅР°СЂРЅРѕРіРѕ С„РѕСЂРјР°С‚Р° `CDAT` РѕСЃС‚Р°С‘С‚СЃСЏ `1`).
