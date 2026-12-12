// Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
// PolyForm Noncommercial License 1.0.0: not for sale, and this notice stays in every copy.
//
// Game Vault's Disney Infinity Base without the toy (see infinity_base.h).

#include "xenia/hid/portal/infinity_base.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/mbedtls/include/mbedtls/aes.h"
#include "third_party/mbedtls/include/mbedtls/sha1.h"
#include <chrono>

#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"

namespace xe {
namespace hid {

namespace {

constexpr uint64_t kScrambleMask = 0x8E55AA1B3999E8AAull;
constexpr size_t kBlock = 16;
constexpr uint8_t kBlocks = uint8_t(InfinityBase::kFigureSize / kBlock);

using Key = std::array<uint8_t, 16>;
using Block = std::array<uint8_t, 16>;

// Each toy's key comes from its serial number.
Key FigureKey(const uint8_t* uid) {
  static constexpr uint8_t kStart[31] = {0xAF, 0x62, 0xD2, 0xEC, 0x04, 0x91, 0x96, 0x8C, 0xC5, 0x2A, 0x1A,
                                         0x71, 0x65, 0xF8, 0x65, 0xFE, '(',  'c',  ')',  ' ',  'D',  'i',
                                         's',  'n',  'e',  'y',  ' ',  '2',  '0',  '1',  '3'};
  uint8_t text[sizeof(kStart) + 7];
  std::memcpy(text, kStart, sizeof(kStart));
  std::memcpy(text + sizeof(kStart), uid, 7);
  uint8_t digest[20];
  mbedtls_sha1(text, sizeof(text), digest);
  Key key;
  for (size_t i = 0; i < key.size(); ++i) key[i] = digest[(i & ~size_t(3)) + (3 - (i & 3))];
  return key;
}

Block Crypt(const Key& key, const uint8_t* in, bool encrypt) {
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  if (encrypt) {
    mbedtls_aes_setkey_enc(&aes, key.data(), 128);
  } else {
    mbedtls_aes_setkey_dec(&aes, key.data(), 128);
  }
  Block out{};
  mbedtls_aes_crypt_ecb(&aes, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, in, out.data());
  mbedtls_aes_free(&aes);
  return out;
}

// CRC-32 as the base's figures use it: starts at 0, not inverted.
uint32_t Crc32(const uint8_t* data, size_t size) {
  uint32_t crc = 0;
  for (size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
  }
  return crc;
}

// The figure's number, 0 when the file is no Infinity figure.
uint32_t FigureId(const uint8_t* data) {
  const Block id = Crypt(FigureKey(data), data + kBlock, false);
  const uint32_t crc = uint32_t(id[12]) << 24 | uint32_t(id[13]) << 16 | uint32_t(id[14]) << 8 | id[15];
  if (id[10] != 0xD1 || id[11] != 0x1F || crc != Crc32(id.data(), 12)) return 0;
  return uint32_t(id[1]) << 16 | uint32_t(id[2]) << 8 | id[3];
}

bool IsFigureFile(const std::filesystem::path& p) {
  std::string ext = xe::path_to_utf8(p.extension());
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
  if (ext != ".bin" && ext != ".inf" && ext != ".dmp" && ext != ".dump" && ext != ".nfc") return false;
  std::error_code ec;
  return std::filesystem::is_regular_file(p, ec) && std::filesystem::file_size(p, ec) >= InfinityBase::kFigureSize;
}

std::string SafeFileName(const std::string& name) {
  std::string out;
  for (char c : name) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (std::isalnum(u) || (c && std::strchr(" -_'().!", c))) out += c;
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
  return out.empty() ? std::string("Figure") : out;
}

uint32_t Descramble(uint64_t value) {
  uint32_t out = 0;
  for (uint64_t mask = kScrambleMask; mask; mask <<= 1, value >>= 1) {
    if (mask >> 63) out = (out << 1) | uint32_t(value & 1);
  }
  return out;
}

uint64_t Scramble(uint32_t value) {
  uint64_t out = 0;
  for (int i = 0; i < 64; ++i) {
    out <<= 1;
    if ((kScrambleMask >> i) & 1) {
      out |= value & 1;
      value >>= 1;
    }
  }
  return out;
}

// Sector and block as the game asks for them, or kBlocks when it is not a data block of the figure.
uint8_t FileBlock(uint8_t sector, uint8_t block) {
  if (sector >= kBlocks / 4 || block >= 3) return kBlocks;  // the 4th block of a sector holds its keys
  return uint8_t(sector * 4 + block);
}

}  // namespace

InfinityBase::Kind InfinityBase::KindOf(uint32_t id) {
  if (id >= 1000000 && id < 2000000) return Kind::kCharacter;
  if (id >= 2000000 && id < 3000000) return Kind::kPlaySet;
  if (id >= 3000000 && id < 4000000) return Kind::kPowerDisc;
  if (id >= 4000000 && id < 5000000) return Kind::kHexDisc;
  return Kind::kUnknown;
}

const char* InfinityBase::PadName(int pad) {
  return pad == 1 ? "Hexagon" : pad == 2 ? "Player 1" : "Player 2";
}

void InfinityBase::SetFigureFolder(const std::filesystem::path& folder) {
  folder_ = folder;
  std::error_code ec;
  std::filesystem::create_directory(folder_, ec);
}

std::vector<std::filesystem::path> InfinityBase::ListFigureFiles() const {
  std::vector<std::filesystem::path> files;
  std::error_code ec;
  if (folder_.empty() || !std::filesystem::is_directory(folder_, ec)) return files;
  for (auto it = std::filesystem::directory_iterator(folder_, ec); !ec && it != std::filesystem::directory_iterator();
       it.increment(ec)) {
    if (IsFigureFile(it->path())) files.push_back(it->path());
  }
  auto lower = [](const std::filesystem::path& p) {
    std::string s = xe::path_to_utf8(p.filename());
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
  };
  std::sort(files.begin(), files.end(), [&](const auto& a, const auto& b) { return lower(a) < lower(b); });
  return files;
}

int InfinityBase::Place(const std::filesystem::path& file, int player, std::string& error) {
  Figure figure;
  {
    std::ifstream in(file, std::ios::binary);
    if (!in || !in.read(reinterpret_cast<char*>(figure.data.data()), figure.data.size())) {
      error = "This figure file can't be read.";
      return -1;
    }
  }
  figure.id = FigureId(figure.data.data());
  figure.file = file;
  figure.present = true;
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& f : figures_) {
    if (f.present && f.file == file) {
      error = "This figure is already on the base.";
      return -1;
    }
  }
  const int player_first = player ? 6 : 3;
  int first = player_first, count = 1;
  switch (KindOf(figure.id)) {
    case Kind::kCharacter:
      break;
    case Kind::kPlaySet:
      first = 0;
      break;
    case Kind::kPowerDisc:
      first = player_first + 1;
      count = 2;
      break;
    case Kind::kHexDisc:
      first = 0;
      count = 3;
      break;
    case Kind::kUnknown:
      error = "This isn't a Disney Infinity figure.";
      return -1;
  }
  int slot = -1;
  for (int i = first; i < first + count && slot < 0; ++i) {
    if (!figures_[i].present) slot = i;
  }
  if (slot < 0) {
    error = fmt::format("The {} spot is taken. Take that figure off first.", PadName(PadOfSlot(first)));
    return -1;
  }
  // The lowest number no figure on the base has.
  for (uint8_t order = 0; order < kSlots; ++order) {
    if (!ByOrder(order)) {
      figure.order = order;
      break;
    }
  }
  figures_[slot] = figure;
  Announce(slot, false);
  Note(fmt::format("{} placed on {} (number {}, tag {})", xe::path_to_utf8(file.filename()), PadName(PadOfSlot(slot)),
                   figure.id, figure.order));
  return slot;
}

bool InfinityBase::Remove(int slot) {
  if (slot < 0 || slot >= kSlots) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  Figure& f = figures_[slot];
  if (!f.present) return false;
  Announce(slot, true);
  Note(fmt::format("{} taken off {}", xe::path_to_utf8(f.file.filename()), PadName(PadOfSlot(slot))));
  f = Figure();
  return true;
}

void InfinityBase::RemoveAll() {
  for (int i = 0; i < kSlots; ++i) Remove(i);
}

InfinityBase::SlotInfo InfinityBase::GetSlot(int slot) {
  SlotInfo info;
  if (slot < 0 || slot >= kSlots) return info;
  std::lock_guard<std::mutex> lock(mutex_);
  const Figure& f = figures_[slot];
  if (!f.present) return info;
  info.present = true;
  info.name = xe::path_to_utf8(f.file.stem());
  info.id = f.id;
  info.pad = PadOfSlot(slot);
  return info;
}

bool InfinityBase::IsPlaced(const std::filesystem::path& file) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& f : figures_) {
    if (f.present && f.file == file) return true;
  }
  return false;
}

std::filesystem::path InfinityBase::CreateFigure(uint32_t id, int series, const std::string& name,
                                                 std::string& error) {
  if (folder_.empty()) {
    error = "There is no figures folder.";
    return {};
  }
  std::error_code ec;
  std::filesystem::create_directory(folder_, ec);
  const std::string base = SafeFileName(name);
  std::filesystem::path file = folder_ / xe::to_path(base + ".bin");
  for (int n = 2; std::filesystem::exists(file, ec) && n < 1000; ++n) {
    file = folder_ / xe::to_path(fmt::format("{} ({}).bin", base, n));
  }
  std::array<uint8_t, kFigureSize> data{};
  // The serial number (the game tells toys apart by it) and the tag's type bytes.
  std::random_device random;
  data[0] = 0x04;
  for (int i = 1; i < 7; ++i) data[i] = uint8_t(random());
  data[7] = 0x89;
  data[8] = 0x44;
  data[10] = 0xC2;
  // Each sector's access bits: sector 0 read-only, the rest the game may write.
  for (size_t sector = 0; sector < kFigureSize / 0x40; ++sector) {
    static constexpr uint8_t kFirst[3] = {0x17, 0x87, 0x8E}, kOther[3] = {0x77, 0x87, 0x88};
    std::memcpy(data.data() + sector * 0x40 + 0x36, sector ? kOther : kFirst, 3);
  }
  const Key key = FigureKey(data.data());
  // Who it is: its number, when its series came out (year, month, day), the series, a mark and the checksum.
  static constexpr uint8_t kDates[3][3] = {{13, 8, 18}, {14, 9, 18}, {15, 8, 28}};
  const int s = std::clamp(series, 1, 3);
  Block who{};
  who[1] = uint8_t(id >> 16);
  who[2] = uint8_t(id >> 8);
  who[3] = uint8_t(id);
  std::memcpy(&who[4], kDates[s - 1], 3);
  who[9] = uint8_t(s);
  who[10] = 0xD1;
  who[11] = 0x1F;
  const uint32_t crc = Crc32(who.data(), 12);
  for (int i = 0; i < 4; ++i) who[12 + i] = uint8_t(crc >> (24 - 8 * i));
  std::memcpy(data.data() + kBlock, Crypt(key, who.data(), true).data(), kBlock);
  // Progress: blank, encrypted.
  const Block zero{};
  const Block blank = Crypt(key, zero.data(), true);
  for (size_t block : {4, 8, 12, 13}) std::memcpy(data.data() + block * kBlock, blank.data(), kBlock);
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  if (!out || !out.write(reinterpret_cast<const char*>(data.data()), data.size())) {
    error = "The figure file couldn't be written.";
    return {};
  }
  Note(fmt::format("new figure {} (number {})", xe::path_to_utf8(file.filename()), id));
  return file;
}

void InfinityBase::Reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  news_.clear();
  replies_.clear();
}

InfinityBase::Figure* InfinityBase::ByOrder(uint8_t order) {
  for (auto& f : figures_) {
    if (f.present && f.order == order) return &f;
  }
  return nullptr;
}

void InfinityBase::Queue(Message m, size_t size) {
  uint8_t sum = 0;
  for (size_t i = 0; i < size; ++i) sum = uint8_t(sum + m[i]);
  m[size] = sum;
  auto& to = m[0] == 0xAB ? news_ : replies_;
  to.push_back(m);
  if (to.size() > 64) to.pop_front();  // a game that never reads: don't grow forever
}

void InfinityBase::Announce(int slot, bool removed) {
  Message m{0xAB, 0x04, uint8_t(PadOfSlot(slot)), 0x09, figures_[slot].order, uint8_t(removed ? 1 : 0)};
  Queue(m, 6);
}

void InfinityBase::Save(const Figure& f) {
  std::ofstream out(f.file, std::ios::binary | std::ios::in | std::ios::out);
  if (!out || !out.write(reinterpret_cast<const char*>(f.data.data()), f.data.size())) {
    Note(fmt::format("couldn't save {}", xe::path_to_utf8(f.file.filename())));
  }
}

void InfinityBase::Seed(uint32_t seed) {
  random_[0] = 0xF1EA5EED;
  random_[1] = random_[2] = random_[3] = seed;
  for (int i = 0; i < 23; ++i) Next();
}

uint32_t InfinityBase::Next() {
  const uint32_t e = random_[0] - std::rotl(random_[1], 27);
  random_[0] = random_[1] ^ std::rotl(random_[2], 17);
  random_[1] = random_[2] + random_[3];
  random_[2] = random_[3] + e;
  random_[3] = e + random_[0];
  return random_[3];
}

void InfinityBase::Command(const uint8_t* p, size_t size) {
  std::lock_guard<std::mutex> lock(mutex_);
  // FF, length (command + number + data), command, number, data, check byte
  if (size < 5 || p[0] != 0xFF || p[1] < 2 || size_t(p[1]) + 3 > size) return;
  const uint8_t number = p[3];
  const uint8_t* data = p + 4;
  const size_t data_size = p[1] - 2;
  Message m{0xAA, 0x01, number};
  switch (p[2]) {
    case 0x80: {  // wake up: the base's versions and serial number
      static constexpr uint8_t kBase[20] = {0x00, 0x0F, 0x01, 0x00, 0x03, 0x02, 0x09, 0x09, 0x43, 0x20,
                                            0x32, 0x62, 0x36, 0x36, 0x4B, 0x34, 0x99, 0x67, 0x31, 0x93};
      m[1] = uint8_t(1 + sizeof(kBase));
      std::memcpy(&m[3], kBase, sizeof(kBase));
      Queue(m, 3 + sizeof(kBase));
      // figures already on the base arrive
      news_.clear();
      for (int i = 0; i < kSlots; ++i) {
        if (figures_[i].present) Announce(i, false);
      }
      return;
    }
    case 0x81: {  // a starting number for the checks below
      uint64_t value = 0;
      for (size_t i = 0; i < 8 && i < data_size; ++i) value = (value << 8) | data[i];
      Seed(Descramble(value));
      break;
    }
    case 0x83: {  // the next check number
      const uint64_t value = Scramble(Next());
      m[1] = 0x09;
      for (int i = 0; i < 8; ++i) m[3 + i] = uint8_t(value >> (56 - 8 * i));
      Queue(m, 11);
      return;
    }
    case 0xA1: {  // which figures are here
      size_t at = 3;
      for (int i = 0; i < kSlots; ++i) {
        if (!figures_[i].present) continue;
        m[at++] = uint8_t(PadOfSlot(i) << 4 | figures_[i].order);
        m[at++] = 0x09;
      }
      m[1] = uint8_t(at - 2);
      Queue(m, at);
      return;
    }
    case 0xA2: {  // read: figure, sector, block
      const Figure* f = data_size >= 2 ? ByOrder(data[0]) : nullptr;
      const uint8_t block = data_size >= 3 ? FileBlock(data[1], data[2]) : kBlocks;
      m[1] = 0x12;
      if (f && block < kBlocks) {
        std::memcpy(&m[4], f->data.data() + block * kBlock, kBlock);
      } else {
        m[3] = 0x80;
      }
      Queue(m, 20);
      return;
    }
    case 0xA3: {  // write: figure, sector, block, 16 bytes
      Figure* f = data_size >= 19 ? ByOrder(data[0]) : nullptr;
      const uint8_t block = f ? FileBlock(data[1], data[2]) : kBlocks;
      m[1] = 0x02;
      if (f && block >= 4 && block < kBlocks) {
        std::memcpy(f->data.data() + block * kBlock, data + 3, kBlock);
        Save(*f);
      } else {
        m[3] = 0x80;
      }
      Queue(m, 4);
      return;
    }
    case 0xB4: {  // a figure's serial number
      const Figure* f = data_size >= 1 ? ByOrder(data[0]) : nullptr;
      m[1] = 0x09;
      if (f) {
        std::memcpy(&m[4], f->data.data(), 7);
      } else {
        m[3] = 0x80;
      }
      Queue(m, 11);
      return;
    }
    case 0x90:  // lights
    case 0x92:
    case 0x93:
    case 0x95:
    case 0x96:
    case 0xB5:  // how often the base looks for figures
      break;
    default:
      Note(fmt::format("unknown base command {:02X}", p[2]));
      break;
  }
  Queue(m, 3);
}

// Game Vault test hook: gv_figure.txt in the app's LocalState (put there over Device Portal) is read, deleted and
// places a figure, so a test gets past "place a figure" with nobody at the console. Text: a file name from the figure
// folder (empty = the first one), then optionally " 2" for Player 2.
static void GvFigureFileCheck(InfinityBase& base) {
  static auto checked = std::chrono::steady_clock::time_point();
  auto now = std::chrono::steady_clock::now();
  if (now - checked < std::chrono::seconds(1)) return;
  checked = now;
  std::error_code ec;
  auto file = xe::filesystem::GetUserFolder() / "gv_figure.txt";
  if (!std::filesystem::exists(file, ec)) return;
  std::string text;
  {
    std::ifstream in(file, std::ios::binary);
    std::getline(in, text);
  }
  std::filesystem::remove(file, ec);
  while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) text.pop_back();
  int player = 1;
  if (text.size() >= 2 && text[text.size() - 2] == ' ' && (text.back() == '1' || text.back() == '2')) {
    player = text.back() - '0';
    text.resize(text.size() - 2);
  }
  std::filesystem::path pick;
  // "make:<number>|<series>|<name>": the figure is made first (as the pause menu's Make does), then placed
  if (text.rfind("make:", 0) == 0) {
    std::string rest = text.substr(5), error;
    size_t b1 = rest.find('|'), b2 = b1 == std::string::npos ? b1 : rest.find('|', b1 + 1);
    if (b2 == std::string::npos) {
      XELOGW("Game Vault: gv_figure.txt: '{}' is not make:<number>|<series>|<name>", text);
      return;
    }
    const uint32_t id = uint32_t(std::strtoul(rest.c_str(), nullptr, 10));
    const int series = std::atoi(rest.c_str() + b1 + 1);
    pick = base.CreateFigure(id, series, rest.substr(b2 + 1), error);
    if (pick.empty()) {
      XELOGW("Game Vault: gv_figure.txt: {} not made: {}", id, error);
      return;
    }
  }
  auto files = base.ListFigureFiles();
  for (const auto& f : files) {
    if (!pick.empty()) break;
    if (text.empty() || xe::path_to_utf8(f.filename()) == text) {
      pick = f;
      break;
    }
  }
  if (pick.empty()) {
    XELOGW("Game Vault: gv_figure.txt: no figure file '{}' ({} in the folder)", text, files.size());
    return;
  }
  std::string error;
  int slot = base.Place(pick, player - 1, error);
  XELOGI("Game Vault: gv_figure.txt: {} on Player {}: {}", xe::path_to_utf8(pick.filename()), player,
         slot < 0 ? error : std::string("placed"));
}

bool InfinityBase::NextMessage(Message& out) {
  GvFigureFileCheck(*this);
  std::lock_guard<std::mutex> lock(mutex_);
  auto& from = replies_.empty() ? news_ : replies_;
  if (from.empty()) return false;
  out = from.front();
  from.pop_front();
  return true;
}

}  // namespace hid
}  // namespace xe
