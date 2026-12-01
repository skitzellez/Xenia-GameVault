// Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
// PolyForm Noncommercial License 1.0.0: not for sale, and this notice stays in every copy.
//
// Game Vault: a Disney Infinity Base without the toy, answering the game's base messages. Written from the base's
// published command set (FF commands, AA replies, AB "a figure came or went"); the Xbox 360 base puts 0B 15 in front
// of each message. Figures are 320 byte files (20 blocks of 16 bytes) and stay encrypted as on the toy: only the
// identity block is opened here, to know which pad a figure belongs on.

#ifndef XENIA_HID_PORTAL_INFINITY_BASE_H_
#define XENIA_HID_PORTAL_INFINITY_BASE_H_

#include <array>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace xe {
namespace hid {

class InfinityBase {
 public:
  // Slots 0-2: the hexagon pad (play sets, hexagonal discs), 3-5: player 1 (character, two power discs), 6-8: player 2.
  static constexpr int kSlots = 9;
  static constexpr size_t kFigureSize = 0x140;
  static constexpr size_t kMessageSize = 30;  // the 32 byte packet without its 0B 15

  enum class Kind { kUnknown, kCharacter, kPlaySet, kPowerDisc, kHexDisc };

  struct SlotInfo {
    bool present = false;
    std::string name;
    uint32_t id = 0;
    int pad = 0;  // 1 hexagon, 2 player 1, 3 player 2
  };

  std::function<void(const std::string&)> note;

  static int PadOfSlot(int slot) { return slot / 3 + 1; }
  static Kind KindOf(uint32_t id);
  static const char* PadName(int pad);

  void SetFigureFolder(const std::filesystem::path& folder);
  std::vector<std::filesystem::path> ListFigureFiles() const;
  // |player| (0 or 1) for characters and power discs; play sets and hexagonal discs go on the hexagon. Slot, or -1.
  int Place(const std::filesystem::path& file, int player, std::string& error);
  bool Remove(int slot);
  void RemoveAll();
  SlotInfo GetSlot(int slot);
  bool IsPlaced(const std::filesystem::path& file);
  std::filesystem::path CreateFigure(uint32_t id, int series, const std::string& name, std::string& error);

  void Reset();  // a new game: forget what is waiting, figures stay
  void Command(const uint8_t* message, size_t size);
  // The next message for the game; false when there is none.
  bool NextMessage(std::array<uint8_t, kMessageSize>& out);

 private:
  struct Figure {
    bool present = false;
    uint8_t order = 0;
    uint32_t id = 0;
    std::filesystem::path file;
    std::array<uint8_t, kFigureSize> data{};
  };
  using Message = std::array<uint8_t, kMessageSize>;

  void Note(const std::string& line) {
    if (note) note(line);
  }
  void Queue(Message message, size_t size);  // adds the check byte at |size|
  void Announce(int slot, bool removed);
  Figure* ByOrder(uint8_t order);
  void Save(const Figure& figure);
  void Seed(uint32_t seed);
  uint32_t Next();

  std::filesystem::path folder_;
  std::mutex mutex_;
  std::array<Figure, kSlots> figures_;
  std::deque<Message> news_;
  std::deque<Message> replies_;
  uint32_t random_[4] = {};
};

}  // namespace hid
}  // namespace xe

#endif  // XENIA_HID_PORTAL_INFINITY_BASE_H_
