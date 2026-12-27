/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Game Vault. All rights reserved.                            *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_LIVE_RELAY_H_
#define XENIA_KERNEL_LIVE_RELAY_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/kernel/socket_transport.h"
#include "xenia/kernel/xnet.h"

namespace xe {
namespace kernel {

// Game Vault: carries the datagrams of an Xbox Live game between two players
// through the Game Vault relay, so no router port has to be opened and two
// consoles behind one router can play together.
//
// Players are told apart by console (MAC), not by public address. The game
// keeps seeing a player's public address as before. Only a player who shares
// that address with this console or with another player gets a made-up one from
// 100.64.0.0/10. A player who doesn't answer on the relay (another Xenia) is
// reached directly, as without the relay.
//
// All addresses and ports here are in network byte order.
namespace live_relay {

// Joins the room of the title. Does nothing when it's already there.
void Start(uint32_t title_id);
bool Active();

// The address the game uses for the player at |address|, or 0 without a relay.
// |session_id| is the session both are in, 0 when unknown.
uint32_t GuestAddress(const XNADDR& address, uint64_t session_id);

// The reverse. False if no such player is known.
bool FindPlayer(uint32_t guest_address, XNADDR* address, uint64_t* session_id);

// Sends a datagram through the relay. False if |to| isn't a player there, and
// the datagram has to go the usual way.
bool Send(uint16_t from_port, const sockaddr_in& to, const uint8_t* data,
          size_t size);

// Relayed datagrams reach the game's socket from a local address. Changes that
// to the player's.
void FixSource(sockaddr* from);

// The local address datagrams of the player at |peer| come from. False if they
// don't come through the relay.
bool LocalAddress(const sockaddr_in& peer, sockaddr_in* local);

// Somebody online in this game right now.
struct PlayerHere {
  uint64_t xuid = 0;
  std::string gamertag;
};
std::vector<PlayerHere> PlayersHere();

// Player 1, as the others see them. Again after a change.
void SetMe(uint64_t online_xuid, const std::string& gamertag);

// Tells a player here that they were added as a friend.
void TellAdded(uint64_t xuid);

// Invites a player here to this console's match. False if they aren't in this
// game right now. Invites() are those that came in, for five minutes.
bool TellInvite(uint64_t xuid);
std::vector<PlayerHere> Invites();
void DropInvite(uint64_t xuid);

// An online XUID as 10 letters and digits, "ABCDE-FGHJK", and back. The two
// bits left over catch most typing mistakes. |text| can be a XUID too.
std::string FriendCode(uint64_t online_xuid);

// The names of the friends on the list, kept between starts (the list itself
// holds only their IDs). FriendName is the last name seen, else their code;
// asking for it also puts the friend among those whose name is kept.
std::string FriendName(uint64_t online_xuid);
void SawName(uint64_t online_xuid, const std::string& gamertag, bool keep = false);
std::optional<uint64_t> ParseFriendCode(std::string_view text);

}  // namespace live_relay
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_LIVE_RELAY_H_
