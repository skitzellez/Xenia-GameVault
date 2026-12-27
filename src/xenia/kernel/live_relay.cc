/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Game Vault. All rights reserved.                            *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/live_relay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <filesystem>
#include <fstream>
#include <vector>

#include "xenia/base/platform.h"

#include <asio.hpp>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/config.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/emulator.h"
#include "xenia/kernel/util/net_utils.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/ui/friends_ui_util.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/net/packet_transport.h"
#include "third_party/fmt/include/fmt/format.h"

DECLARE_string(systemlink_linkplay_relay);

DEFINE_bool(live_relay, true,
            "Reach other Game Vault players of an Xbox Live game through the "
            "Game Vault relay, so no router port has to be opened.",
            "Live");

namespace xe {
namespace kernel {
namespace live_relay {

namespace {

using net::secure::Mac;

// A frame is an Ethernet header, then the kind.
constexpr size_t kHeader = 15;
constexpr uint8_t kEtherType[2] = {0x88, 0xB5};  // Local experimental.
// Asks a player for a kPong. Both carry the sender's public address and the
// session, 12 bytes.
constexpr uint8_t kPing = 1;
constexpr uint8_t kPong = 2;
// The two ports, then the game's datagram.
constexpr uint8_t kData = 3;
// To everybody: the sender's online XUID and gamertag. kHereToo is the answer
// to somebody new, kAdded tells a player they were added as a friend.
constexpr uint8_t kHere = 4;
constexpr uint8_t kHereToo = 5;
constexpr uint8_t kAdded = 6;
constexpr uint8_t kInvite = 7;  // Come and join my match.
constexpr uint64_t kHereMs = 10000;
constexpr uint64_t kInviteMs = 5 * 60 * 1000;
constexpr size_t kGamertag = 15;
constexpr Mac kEverybody = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
// What the relay passes on.
constexpr size_t kMaxFrame = 1590;

constexpr size_t kMaxPlayers = 1024;
constexpr size_t kMaxProxies = 256;

uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct Player {
  Mac mac{};
  uint32_t guest = 0;   // The address the game knows.
  uint32_t online = 0;  // The public address.
  uint64_t session = 0;
  bool heard = false;  // Answered on the relay.
  uint64_t first_ping = 0;
  uint64_t last_ping = 0;
  uint64_t xuid = 0;
  std::string gamertag;
  uint64_t here_at = 0;
  bool added_me = false;
  uint64_t invite_at = 0;  // When they last invited this console.
};

// A local socket that hands the datagrams of one player's port to the game.
struct Proxy {
  explicit Proxy(asio::io_context& io) : socket(io) {}
  asio::ip::udp::socket socket;
  uint32_t guest = 0;
  uint16_t port = 0;
};

class Relay {
 public:
  Relay(const Mac& mac, uint32_t online, uint32_t title_id)
      : mac_(mac), online_(online), title_id_(title_id) {}

  bool Open(net::secure::UdpEndpoint endpoint) {
    std::string error;
    transport_ = net::secure::OpenRelayTransport(
        mac_, endpoint, fmt::format("live-{:08X}", title_id_), error);
    if (!transport_) {
      XELOGE("Live relay: {}", error);
      return false;
    }
    thread_ = std::thread([this] { Run(); });
    return true;
  }

  uint32_t title_id() const { return title_id_; }

  void SetMe(uint64_t xuid, const std::string& gamertag) {
    std::lock_guard lock(mutex_);
    if (my_xuid_ != xuid || my_gamertag_ != gamertag) {
      my_xuid_ = xuid;
      my_gamertag_ = gamertag;
      next_here_ = 0;
    }
  }

  std::vector<PlayerHere> PlayersHere() {
    std::lock_guard lock(mutex_);
    std::vector<PlayerHere> here;
    const uint64_t now = Now();
    for (const auto& [mac, player] : players_) {
      if (player.xuid && now - player.here_at < 3 * kHereMs + 2000) {
        here.push_back({player.xuid, player.gamertag});
      }
    }
    return here;
  }

  void TellAdded(uint64_t xuid) {
    std::lock_guard lock(mutex_);
    for (const auto& [mac, player] : players_) {
      if (player.xuid == xuid) {
        SayHere(mac, kAdded);
      }
    }
  }

  bool TellInvite(uint64_t xuid) {
    std::lock_guard lock(mutex_);
    const uint64_t now = Now();
    bool told = false;
    for (const auto& [mac, player] : players_) {
      if (xuid && player.xuid == xuid &&
          now - player.here_at < 3 * kHereMs + 2000) {
        SayHere(mac, kInvite);
        told = true;
      }
    }
    return told;
  }

  std::vector<PlayerHere> Invites() {
    std::lock_guard lock(mutex_);
    std::vector<PlayerHere> list;
    const uint64_t now = Now();
    for (const auto& [mac, player] : players_) {
      if (player.invite_at && now - player.invite_at < kInviteMs &&
          now - player.here_at < 3 * kHereMs + 2000) {
        list.push_back({player.xuid, player.gamertag});
      }
    }
    return list;
  }

  void DropInvite(uint64_t xuid) {
    std::lock_guard lock(mutex_);
    for (auto& [mac, player] : players_) {
      if (player.xuid == xuid) {
        player.invite_at = 0;
      }
    }
  }

  uint32_t GuestAddress(const XNADDR& address, uint64_t session_id) {
    Mac mac;
    std::copy_n(address.abEnet, mac.size(), mac.begin());
    if (mac == Mac{} || (mac[0] & 1)) {
      return 0;
    }
    std::lock_guard lock(mutex_);
    Player* player = Add(mac, address.inaOnline.s_addr);
    if (!player) {
      return 0;
    }
    if (session_id) {
      player->session = session_id;
    }
    // Pinged even if it was heard, since it learns the session that way.
    player->last_ping = 0;
    PingIfDue(*player);
    return player->guest;
  }

  bool FindPlayer(uint32_t guest, XNADDR* address, uint64_t* session_id) {
    std::lock_guard lock(mutex_);
    Player* player = Find(guest);
    if (!player) {
      return false;
    }
    std::memset(address, 0, sizeof(*address));
    const uint32_t online = player->online ? player->online : guest;
    address->ina.s_addr = online;
    address->inaOnline.s_addr = online;
    address->wPortOnline = xe::kernel::kernel_state()->GetXboxLiveAPI()->GetPlayerPort();
    address->abOnline.platform_type = PLATFORM_TYPE::Xbox360;
    std::copy(player->mac.begin(), player->mac.end(), address->abEnet);
    *session_id = player->session;
    return true;
  }

  bool Send(uint16_t from_port, const sockaddr_in& to, const uint8_t* data,
            size_t size) {
    std::lock_guard lock(mutex_);
    Player* player = Find(to.sin_addr.s_addr);
    if (!player) {
      return false;
    }
    if (!player->heard) {
      PingIfDue(*player);
      // A made-up address leads nowhere else, and a lost datagram is normal.
      return player->guest != player->online;
    }
    if (kHeader + 4 + size > kMaxFrame) {
      return player->guest != player->online;
    }
    Begin(player->mac, kData);
    Append(&from_port, sizeof(from_port));
    Append(&to.sin_port, sizeof(to.sin_port));
    Append(data, size);
    transport_->Send(frame_);
    return true;
  }

  void FixSource(sockaddr_in* from) {
    std::lock_guard lock(proxy_mutex_);
    auto it = by_local_port_.find(from->sin_port);
    if (it != by_local_port_.end()) {
      from->sin_addr.s_addr = it->second->guest;
      from->sin_port = it->second->port;
    }
  }

  bool LocalAddress(const sockaddr_in& peer, sockaddr_in* local) {
    {
      std::lock_guard lock(mutex_);
      Player* player = Find(peer.sin_addr.s_addr);
      if (!player || (!player->heard && player->guest == player->online)) {
        return false;
      }
    }
    std::lock_guard lock(proxy_mutex_);
    Proxy* proxy = GetProxy(peer.sin_addr.s_addr, peer.sin_port);
    if (!proxy) {
      return false;
    }
    asio::error_code ec;
    *local = peer;
    local->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local->sin_port = htons(proxy->socket.local_endpoint(ec).port());
    return !ec;
  }

 private:
  Player* Find(uint32_t guest) {
    auto it = by_guest_.find(guest);
    return it != by_guest_.end() ? &players_.at(it->second) : nullptr;
  }

  // |online| is 0 when unknown.
  Player* Add(const Mac& mac, uint32_t online) {
    auto it = players_.find(mac);
    if (it == players_.end()) {
      if (players_.size() >= kMaxPlayers) {
        return nullptr;
      }
      it = players_.emplace(mac, Player{}).first;
      it->second.mac = mac;
    }
    Player& player = it->second;
    if (player.guest && (!online || online == player.online)) {
      return &player;
    }
    // A game that already has this player's address keeps it while the player
    // is only moving from unknown to known.
    const bool keep = player.guest && !player.online;
    player.online = online;
    if (!keep) {
      by_guest_.erase(player.guest);
      player.guest = online;
      if (!online || online == online_ || by_guest_.count(online)) {
        // 100.64.0.0/10 is never anybody's public address.
        uint32_t low = (uint32_t(mac[3]) << 16 | mac[4] << 8 | mac[5]);
        do {
          player.guest = htonl(0x64400000 | (low++ & 0x3FFFFF));
        } while (by_guest_.count(player.guest));
      }
      by_guest_[player.guest] = mac;
    }
    return &player;
  }

  void Begin(const Mac& to, uint8_t kind) {
    frame_.clear();
    Append(to.data(), to.size());
    Append(mac_.data(), mac_.size());
    Append(kEtherType, sizeof(kEtherType));
    Append(&kind, 1);
  }
  void Append(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    frame_.insert(frame_.end(), bytes, bytes + size);
  }

  void Greet(const Player& player, uint8_t kind) {
    Begin(player.mac, kind);
    Append(&online_, sizeof(online_));
    Append(&player.session, sizeof(player.session));
    transport_->Send(frame_);
  }

  // Often while a player is new, then now and then.
  void PingIfDue(Player& player) {
    const uint64_t now = Now();
    if (!player.first_ping) {
      player.first_ping = now;
    }
    const uint64_t wait = now - player.first_ping < 15000 ? 250 : 4000;
    if (player.last_ping && now - player.last_ping < wait) {
      return;
    }
    player.last_ping = now;
    Greet(player, kPing);
  }

  void SayHere(const Mac& to, uint8_t kind) {
    if (!my_xuid_ || my_gamertag_.empty()) {
      return;
    }
    Begin(to, kind);
    Append(&my_xuid_, sizeof(my_xuid_));
    Append(my_gamertag_.data(), std::min(my_gamertag_.size(), kGamertag));
    transport_->Send(frame_);
  }

  void HandleHere(const Mac& mac, uint8_t kind, const uint8_t* body,
                  size_t size) {
    uint64_t xuid = 0;
    if (size < sizeof(xuid) + 1 || size > sizeof(xuid) + kGamertag) {
      return;
    }
    std::memcpy(&xuid, body, sizeof(xuid));
    const std::string gamertag(reinterpret_cast<const char*>(body) + 8,
                               size - 8);
    if (!IsOnlineXUID(xuid) || !xam::ProfileManager::IsGamertagValid(gamertag)) {
      return;
    }
    bool added = false, invited = false;
    {
      std::lock_guard lock(mutex_);
      Player* player = Add(mac, 0);
      if (!player || xuid == my_xuid_) {
        return;
      }
      player->xuid = xuid;
      player->gamertag = gamertag;
      player->here_at = Now();
      SawName(xuid, gamertag);
      if (kind == kHere) {
        SayHere(mac, kHereToo);
      }
      if (kind == kAdded && !player->added_me) {
        player->added_me = added = true;
      }
      if (kind == kInvite) {
        // One notice a minute per player, however often they press.
        invited = !player->invite_at || Now() - player->invite_at > 60000;
        if (invited) {
          player->invite_at = Now();
        }
      }
    }
    if (added) {
      xe::kernel::xam::ui::ShowFriendNotification(
          xe::kernel::kernel_state()->emulator()->imgui_drawer(), "New Friend",
          fmt::format(fmt::runtime(xe::kernel::xam::ui::Translated(
                          "{} added you as a friend")),
                      gamertag));
    }
    if (invited) {
      XELOGI("Live relay: an invite came in");
      xe::kernel::xam::ui::ShowFriendNotification(
          xe::kernel::kernel_state()->emulator()->imgui_drawer(),
          fmt::format(fmt::runtime(xe::kernel::xam::ui::Translated(
                          "{} invites you to play")),
                      gamertag),
          xe::kernel::xam::ui::Translated(
              "Hold View + Menu, then pick Friends & Online"));
    }
  }

  void Run() {
    std::vector<uint8_t> frame;
    while (transport_->healthy()) {
      {
        std::lock_guard lock(mutex_);
        const uint64_t now = Now();
        if (now >= next_here_) {
          next_here_ = now + kHereMs;
          SayHere(kEverybody, kHere);
        }
      }
      if (transport_->Receive(frame, 1000)) {
        Handle(frame);
      }
    }
    XELOGE("Live relay: stopped");
  }

  void Handle(const std::vector<uint8_t>& frame) {
    if (frame.size() < kHeader ||
        !std::equal(std::begin(kEtherType), std::end(kEtherType),
                    frame.begin() + 12)) {
      return;
    }
    const bool to_me = std::equal(mac_.begin(), mac_.end(), frame.begin());
    if (!to_me && frame[14] != kHere) {
      return;
    }
    Mac mac;
    std::copy_n(frame.begin() + 6, mac.size(), mac.begin());
    const uint8_t kind = frame[14];
    const uint8_t* body = frame.data() + kHeader;
    const size_t size = frame.size() - kHeader;

    if (kind == kHere || kind == kHereToo || kind == kAdded ||
        kind == kInvite) {
      HandleHere(mac, kind, body, size);
      return;
    }

    uint32_t guest = 0;
    {
      std::lock_guard lock(mutex_);
      uint32_t online = 0;
      uint64_t session = 0;
      if (kind == kPing || kind == kPong) {
        if (size < 12) {
          return;
        }
        std::memcpy(&online, body, 4);
        std::memcpy(&session, body + 4, 8);
      }
      Player* player = Add(mac, online);
      if (!player) {
        return;
      }
      if (!player->heard) {
        player->heard = true;
        XELOGI("Live relay: player {} is here{}", players_.size(),
               player->guest != player->online ? " (shares an address)" : "");
      }
      if (session) {
        player->session = session;
      }
      if (kind == kPing) {
        Greet(*player, kPong);
      }
      guest = player->guest;
    }

    if (kind != kData || size < 4) {
      return;
    }
    uint16_t from_port, to_port;
    std::memcpy(&from_port, body, 2);
    std::memcpy(&to_port, body + 2, 2);
    std::lock_guard lock(proxy_mutex_);
    Proxy* proxy = GetProxy(guest, from_port);
    if (proxy) {
      asio::error_code ec;
      proxy->socket.send_to(
          asio::buffer(body + 4, size - 4),
          {asio::ip::address_v4::loopback(), ntohs(to_port)}, 0, ec);
    }
  }

  // With proxy_mutex_ held.
  Proxy* GetProxy(uint32_t guest, uint16_t port) {
    const uint64_t key = uint64_t(guest) << 16 | port;
    auto it = proxies_.find(key);
    if (it != proxies_.end()) {
      return it->second.get();
    }
    if (proxies_.size() >= kMaxProxies) {
      return nullptr;
    }
    auto proxy = std::make_unique<Proxy>(io_);
    asio::error_code ec;
    proxy->socket.open(asio::ip::udp::v4(), ec);
    if (!ec) {
      proxy->socket.bind({asio::ip::address_v4::loopback(), 0}, ec);
    }
    const uint16_t local = ec ? 0 : proxy->socket.local_endpoint(ec).port();
    if (ec) {
      XELOGE("Live relay: no local socket: {}", ec.message());
      return nullptr;
    }
    proxy->socket.non_blocking(true, ec);
    proxy->guest = guest;
    proxy->port = port;
    Proxy* result = proxy.get();
    by_local_port_[htons(local)] = result;
    proxies_.emplace(key, std::move(proxy));
    return result;
  }

  const Mac mac_;
  const uint32_t online_;
  const uint32_t title_id_;
  uint64_t my_xuid_ = 0;
  std::string my_gamertag_;
  uint64_t next_here_ = 0;

  // mutex_ also covers sending, since the transport's Send isn't thread safe.
  std::mutex mutex_;
  std::unique_ptr<net::secure::PacketTransport> transport_;
  std::vector<uint8_t> frame_;
  std::map<Mac, Player> players_;
  std::map<uint32_t, Mac> by_guest_;

  std::mutex proxy_mutex_;
  asio::io_context io_;
  std::map<uint64_t, std::unique_ptr<Proxy>> proxies_;
  std::map<uint16_t, Proxy*> by_local_port_;

  std::thread thread_;
};

// Never deleted: game threads can still be sending while another title starts.
std::atomic<Relay*> relay{nullptr};
std::mutex start_mutex;

}  // namespace

bool Active() { return relay.load(std::memory_order_acquire) != nullptr; }

namespace {

struct FriendNames {
  std::mutex mutex;
  bool read = false;
  std::map<uint64_t, std::string> names;  // Empty: a friend not seen yet.

  static std::filesystem::path File() {
    return config::gamevault_settings_folder.empty()
               ? std::filesystem::path()
               : config::gamevault_settings_folder / "friend_names.txt";
  }
  void Read() {
    if (read) {
      return;
    }
    read = true;
    const auto file = File();
    std::ifstream in(file);
    std::string line;
    while (!file.empty() && std::getline(in, line)) {
      const size_t tab = line.find('\t');
      if (tab == 16) {
        names[std::strtoull(line.c_str(), nullptr, 16)] = line.substr(17);
      }
    }
  }
  void Write() {
    const auto file = File();
    if (file.empty()) {
      return;
    }
    std::ofstream out(file, std::ios::trunc);
    for (const auto& [xuid, name] : names) {
      if (!name.empty()) {
        out << fmt::format("{:016X}\t{}\n", xuid, name);
      }
    }
  }
};

FriendNames& Names() {
  static FriendNames* names = new FriendNames();
  return *names;
}

}  // namespace

std::string FriendName(uint64_t online_xuid) {
  auto& n = Names();
  std::lock_guard lock(n.mutex);
  n.Read();
  const std::string& name = n.names[online_xuid];
  return name.empty() ? FriendCode(online_xuid) : name;
}

void SawName(uint64_t online_xuid, const std::string& gamertag, bool keep) {
  if (gamertag.empty() || gamertag == FriendCode(online_xuid)) {
    return;
  }
  auto& n = Names();
  std::lock_guard lock(n.mutex);
  n.Read();
  const auto it = n.names.find(online_xuid);
  if (it == n.names.end() ? !keep : it->second == gamertag) {
    return;
  }
  n.names[online_xuid] = gamertag;
  n.Write();
}

void Start(uint32_t title_id) {
  std::lock_guard lock(start_mutex);
  if (!cvars::live_relay || !title_id) {
    return;
  }
  if (Relay* running = relay.load(); running && running->title_id() == title_id) {
    return;
  }
  const std::string& text = cvars::systemlink_linkplay_relay;
  const size_t colon = text.rfind(':');
  asio::error_code ec;
  const auto address =
      asio::ip::make_address_v4(text.substr(0, std::min(colon, text.size())), ec);
  const int port =
      colon == std::string::npos ? 0 : std::atoi(text.c_str() + colon + 1);
  if (ec || port <= 0 || port > 0xFFFF) {
    XELOGE("Live relay: the relay's address is not valid");
    return;
  }

  Mac mac;
  std::copy_n(GetConsoleMacAddress().raw(), mac.size(), mac.begin());
  const uint32_t online =
      xe::kernel::kernel_state()->GetXboxLiveAPI()->OnlineIP().sin_addr.s_addr;
  auto next = std::make_unique<Relay>(mac, online, title_id);
  if (next->Open({address.to_uint(), uint16_t(port)})) {
    relay.store(next.release(), std::memory_order_release);
    XELOGI("Live relay: on for {:08X}", title_id);
  }
}

std::vector<PlayerHere> PlayersHere() {
  Relay* r = relay.load(std::memory_order_acquire);
  return r ? r->PlayersHere() : std::vector<PlayerHere>();
}

void SetMe(uint64_t online_xuid, const std::string& gamertag) {
  if (Relay* r = relay.load(std::memory_order_acquire)) {
    r->SetMe(online_xuid, gamertag);
  }
}

void TellAdded(uint64_t xuid) {
  if (Relay* r = relay.load(std::memory_order_acquire)) {
    r->TellAdded(xuid);
  }
}

bool TellInvite(uint64_t xuid) {
  Relay* r = relay.load(std::memory_order_acquire);
  return r && r->TellInvite(xuid);
}

std::vector<PlayerHere> Invites() {
  Relay* r = relay.load(std::memory_order_acquire);
  return r ? r->Invites() : std::vector<PlayerHere>();
}

void DropInvite(uint64_t xuid) {
  if (Relay* r = relay.load(std::memory_order_acquire)) {
    r->DropInvite(xuid);
  }
}

namespace {
// No I, L, O or U: they look like 1, 0 and V.
constexpr std::string_view kCodeLetters = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
constexpr uint64_t kXuidLow = 0xFFFFFFFFFFFFull;

uint64_t CodeCheck(uint64_t low) {
  uint64_t sum = 0;
  for (int i = 0; i < 48; i += 5) {
    sum = sum * 3 + ((low >> i) & 31);
  }
  return (sum ^ sum >> 2 ^ sum >> 5) & 3;
}
}  // namespace

std::string FriendCode(uint64_t online_xuid) {
  if (!IsOnlineXUID(online_xuid)) {
    return "";
  }
  const uint64_t low = online_xuid & kXuidLow;
  const uint64_t bits = low << 2 | CodeCheck(low);
  std::string code;
  for (int i = 45; i >= 0; i -= 5) {
    code += kCodeLetters[(bits >> i) & 31];
    if (i == 25) {
      code += '-';
    }
  }
  return code;
}

std::optional<uint64_t> ParseFriendCode(std::string_view text) {
  std::string clean;
  for (char c : text) {
    if (c == '-' || c == ' ') {
      continue;
    }
    c = c >= 'a' && c <= 'z' ? char(c - 'a' + 'A') : c;
    clean += c;
  }
  if (clean.size() == 16) {
    uint64_t xuid = 0;
    for (char c : clean) {
      const int digit = c >= '0' && c <= '9'   ? c - '0'
                        : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                               : -1;
      if (digit < 0) {
        return std::nullopt;
      }
      xuid = xuid << 4 | uint64_t(digit);
    }
    return IsOnlineXUID(xuid) ? std::optional(xuid) : std::nullopt;
  }
  if (clean.size() != 10) {
    return std::nullopt;
  }
  uint64_t bits = 0;
  for (char c : clean) {
    c = c == 'O' ? '0' : c == 'I' || c == 'L' ? '1' : c == 'U' ? 'V' : c;
    const size_t at = kCodeLetters.find(c);
    if (at == std::string_view::npos) {
      return std::nullopt;
    }
    bits = bits << 5 | at;
  }
  const uint64_t low = bits >> 2;
  if (CodeCheck(low) != (bits & 3)) {
    return std::nullopt;
  }
  return 0x0009000000000000ull | low;
}

uint32_t GuestAddress(const XNADDR& address, uint64_t session_id) {
  Relay* r = relay.load(std::memory_order_acquire);
  return r ? r->GuestAddress(address, session_id) : 0;
}

bool FindPlayer(uint32_t guest_address, XNADDR* address, uint64_t* session_id) {
  Relay* r = relay.load(std::memory_order_acquire);
  return r && r->FindPlayer(guest_address, address, session_id);
}

bool Send(uint16_t from_port, const sockaddr_in& to, const uint8_t* data,
          size_t size) {
  Relay* r = relay.load(std::memory_order_acquire);
  return r && r->Send(from_port, to, data, size);
}

void FixSource(sockaddr* from) {
  Relay* r = relay.load(std::memory_order_acquire);
  auto* from_in = reinterpret_cast<sockaddr_in*>(from);
  if (r && from_in->sin_family == AF_INET &&
      from_in->sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
    r->FixSource(from_in);
  }
}

bool LocalAddress(const sockaddr_in& peer, sockaddr_in* local) {
  Relay* r = relay.load(std::memory_order_acquire);
  return r && r->LocalAddress(peer, local);
}

}  // namespace live_relay
}  // namespace kernel
}  // namespace xe
