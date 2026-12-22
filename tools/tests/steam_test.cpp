// The Steam transport against a made-up Steam: lobbies that cannot be created or joined, a host that
// leaves and comes back, strangers. Started by run_tests.py.
#include "runtime/game/coop_steam.cpp"

#include <cstdarg>
#include <deque>
#include <map>

using namespace rt::game::coopsteam;

namespace rt {
Level log_level() { return Level::Fatal; }
void log_write(Level, const char*, const std::string&) {}
}  // namespace rt
namespace ac4 {
std::string strprintf(const char* f, ...) {
  char b[2048];
  va_list a;
  va_start(a, f);
  std::vsnprintf(b, sizeof b, f, a);
  va_end(a);
  return b;
}
}  // namespace ac4

namespace {
int failures = 0, checks = 0;
#define CHECK(x)                                                    \
  do {                                                              \
    ++checks;                                                       \
    if (!(x)) ++failures, std::printf("FAIL line %d: %s\n", __LINE__, #x); \
  } while (0)

// The made-up Steam. Calls are recorded; the test answers them by handing over callbacks.
int creates = 0, joins = 0, leaves = 0, sends = 0, released = 0;
uint64_t joined = 0, friend_lobby = 0, sent_to = 0;
std::map<uint64_t, uint64_t> owners;  // the AC4 lobbies that exist, and their hosts
std::vector<uint64_t> members;
struct Msg {
  const void* data;
  int32_t size, pad;
  uint64_t from;
};
std::deque<Msg*> inbox;
constexpr uint64_t kMe = 100, kHostId = 200, kStranger = 300;

void fake_steam(bool host) {
  g_api = SteamApi{};
  g_api.GetHSteamPipe = [] { return int32_t(1); };
  g_api.ManualDispatch_RunFrame = [](int32_t) {};
  g_api.ManualDispatch_GetNextCallback = [](int32_t, CallbackMsg_t*) { return false; };
  g_api.MM_CreateLobby = [](void*, int32_t, int32_t) { ++creates; return uint64_t(1); };
  g_api.MM_JoinLobby = [](void*, uint64_t l) { ++joins; joined = l; return uint64_t(1); };
  g_api.MM_LeaveLobby = [](void*, uint64_t) { ++leaves; };
  g_api.MM_SetLobbyData = [](void*, uint64_t, const char*, const char*) { return true; };
  g_api.MM_GetLobbyData = [](void*, uint64_t l, const char*) { return owners.count(l) ? "1" : ""; };
  g_api.MM_SetLobbyJoinable = [](void*, uint64_t, bool) { return true; };
  g_api.MM_GetLobbyOwner = [](void*, uint64_t l) { return owners.count(l) ? owners[l] : uint64_t(0); };
  g_api.MM_GetNumLobbyMembers = [](void*, uint64_t) { return int32_t(members.size()); };
  g_api.MM_GetLobbyMemberByIndex = [](void*, uint64_t, int32_t i) { return members[size_t(i)]; };
  g_api.Friends_SetRichPresence = [](void*, const char*, const char*) { return true; };
  g_api.Friends_ClearRichPresence = [](void*) {};
  g_api.Friends_ActivateGameOverlayInviteDialog = [](void*, uint64_t) {};
  g_api.Friends_GetFriendCount = [](void*, int32_t) { return int32_t(1); };
  g_api.Friends_GetFriendByIndex = [](void*, int32_t, int32_t) { return kHostId; };
  g_api.Friends_GetFriendGamePlayed = [](void*, uint64_t, FriendGameInfo_t* i) {
    *i = FriendGameInfo_t{};
    i->game_id = kSpacewarAppId;
    i->lobby_id = friend_lobby;
    return true;
  };
  g_api.Identity_SetSteamID64 = [](void* p, uint64_t id) { std::memcpy(p, &id, 8); };
  g_api.Identity_GetSteamID64 = [](const void* p) { uint64_t id; std::memcpy(&id, p, 8); return id; };
  g_api.Net_SendMessageToUser = [](void*, const void* ident, const void*, uint32_t, int32_t, int32_t) {
    ++sends;
    std::memcpy(&sent_to, ident, 8);
    return kEResultOK;
  };
  g_api.Net_ReceiveMessagesOnChannel = [](void*, int32_t, void** out, int32_t) {
    int32_t n = 0;
    while (!inbox.empty()) out[n++] = inbox.front(), inbox.pop_front();
    return n;
  };
  g_api.Net_AcceptSessionWithUser = [](void*, const void*) { return true; };
  g_api.Net_CloseSessionWithUser = [](void*, const void*) { return true; };
  g_api.Net_MessageRelease = [](void*) { ++released; };
  g_api.Shutdown = [] {};
  static int object;
  g_mm = g_friends = g_net = &object;
  g_self_id = kMe;
  g_host = host;
  g_active = true;
  SetEnvironmentVariableA("AC4_COOP_STEAM_NO_CLIPBOARD", "1");
}
void step() { pump([](uint64_t, const uint8_t*, size_t) {}); }
void after_a_while() {  // the pause before the next try is over
  g_lobby_retry_ms = 0;
  g_last_friend_scan_ms = 0;
  step();
}
void answer_create(int32_t result, uint64_t lobby) {
  LobbyCreated_t e{};
  e.result = result;
  e.lobby = lobby;
  handle_callback(kCbLobbyCreated, reinterpret_cast<const uint8_t*>(&e), sizeof e);
}
void answer_join(uint64_t lobby, uint32_t response) {
  LobbyEnter_t e{};
  e.lobby = lobby;
  e.response = response;
  handle_callback(kCbLobbyEnter, reinterpret_cast<const uint8_t*>(&e), sizeof e);
}
void member_change(uint64_t lobby, uint64_t who, uint32_t change) {
  LobbyChatUpdate_t e{};
  e.lobby = lobby;
  e.user_changed = who;
  e.state_change = change;
  handle_callback(kCbLobbyChatUpdate, reinterpret_cast<const uint8_t*>(&e), sizeof e);
}

void host_side() {
  fake_steam(true);
  create_lobby();
  CHECK(creates == 1);
  answer_create(2, 0);
  CHECK(status_label().find("CreateLobby failed") != std::string::npos);
  step();
  CHECK(creates == 1);  // not at once
  after_a_while();
  CHECK(creates == 2);
  g_lobby_call_ms = GetTickCount64() - kLobbyCallTimeoutMs - 1;  // Steam never answers this one
  step();
  CHECK(status_label().find("did not answer") != std::string::npos);
  after_a_while();
  CHECK(creates == 3);
  answer_create(kEResultOK, 5000);
  answer_create(kEResultOK, 5000);  // Steam delivers it twice
  CHECK(lobby_id() == 5000);
  CHECK(status_label() == "Steam lobby 5000");
  after_a_while();
  CHECK(creates == 3);

  members = {kMe};
  member_change(5000, kHostId, kChatStateEntered);
  members.push_back(kHostId);
  CHECK(peer_steam_id() == kHostId);
  CHECK(take_peer_changed());
  uint8_t data[4] = {1, 2, 3, 4};
  Msg good{data, 4, 0, kHostId}, bad{data, 4, 0, kStranger};
  inbox = {&bad, &good, &bad};
  int got = 0;
  pump([&](uint64_t from, const uint8_t*, size_t n) { got += from == kHostId && n == 4; });
  CHECK(got == 1);
  CHECK(released == 3);
  CHECK(peer_steam_id() == kHostId);
  member_change(5000, kHostId, 0x04);  // the partner's connection broke, then they come back
  CHECK(peer_steam_id() == 0);
  member_change(5000, kHostId, kChatStateEntered);
  CHECK(peer_steam_id() == kHostId);
  CHECK(lobby_id() == 5000);
}

void join_side() {
  fake_steam(false);
  owners[6000] = kHostId;
  g_wanted_lobby = 6000;
  g_auto_join = false;
  begin_join_lobby(6000);
  CHECK(joins == 1 && joined == 6000);
  answer_join(6000, 4);
  CHECK(status_label().find("is full") != std::string::npos);
  step();
  CHECK(joins == 1);
  after_a_while();
  CHECK(joins == 2 && joined == 6000);
  answer_join(6000, kChatEnterSuccess);
  CHECK(lobby_id() == 6000 && peer_steam_id() == kHostId);
  CHECK(status_label() == "Steam lobby 6000");
  uint8_t b = 0;
  CHECK(send(&b, 1) && sent_to == kHostId);

  // the host leaves and starts the game again: a new lobby, found through the friends list
  member_change(6000, kHostId, 0x02);
  CHECK(lobby_id() == 0 && peer_steam_id() == 0);
  CHECK(!send(&b, 1));
  friend_lobby = 7000;  // first a friend's lobby of another game
  after_a_while();
  CHECK(joined == 7000);
  answer_join(7000, kChatEnterSuccess);
  CHECK(lobby_id() == 0);
  const int before = joins;
  after_a_while();
  CHECK(joins == before);  // that one is not tried again
  owners[8000] = kHostId;
  friend_lobby = 8000;
  after_a_while();
  CHECK(joined == 8000);
  answer_join(8000, kChatEnterSuccess);
  CHECK(lobby_id() == 8000 && peer_steam_id() == kHostId);

  // an invitation to another game while in this one
  owners[9000] = kStranger;
  GameLobbyJoinRequested_t e{};
  e.lobby = 9000;
  handle_callback(kCbGameLobbyJoinRequested, reinterpret_cast<const uint8_t*>(&e), sizeof e);
  CHECK(joined == 9000 && peer_steam_id() == 0);
  answer_join(9000, kChatEnterSuccess);
  CHECK(peer_steam_id() == kStranger);
}
}  // namespace

int main(int argc, char** argv) {
  const bool host = argc > 1 && argv[1][0] == 'h';
  host ? host_side() : join_side();
  std::printf("steam, %s: %d check(s), %d failure(s)\n", host ? "host" : "join", checks, failures);
  return failures != 0;
}
