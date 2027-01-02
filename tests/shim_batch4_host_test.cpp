#include <iterator>
#include <filesystem>
#include <fstream>
// Phase F batch 4: sockets (loopback), offline WinHTTP/Steam, AGS,
// toolhelp, setjmp/longjmp, honest failure codes.
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/audio.h"
#include "dmc5rt/input.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <chrono>
using namespace dmc5rt;
static GuestCtx ctx;
static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
  std::printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)
static uint64_t call(const char* dll, const char* name, uint64_t a=0,
                     uint64_t b=0, uint64_t c=0, uint64_t d=0) {
  ShimFn fn = find_shim(dll, name);
  if (!fn) { checks++; fails++;
    std::printf("FAIL missing %s!%s\n", dll, name); return 0; }
  ctx.gpr[RCX]=a; ctx.gpr[RDX]=b; ctx.gpr[8]=c; ctx.gpr[9]=d; fn(ctx);
  return ctx.gpr[RAX];
}
static void stack(int idx, uint64_t v) {
  guest_write(ctx, ctx.gpr[RSP] + 0x28 + idx * 8, v);
}
static void put8(uint64_t at, const char* s) {
  std::memcpy(ctx.mem+at, s, std::strlen(s)+1);
}
static void put16(uint64_t at, const char* s) {
  for (size_t i=0;;i++){ guest_write(ctx, at+i*2, (uint16_t)s[i]);
    if(!s[i]) break; }
}
enum : uint64_t { A=0x2000,B=0x3000,C=0x4000,D=0x5000,E=0x6000,F=0x7000 };
int main() {
  // DLC layout (device 2027-01-02): one numeric folder per DLC
  // app id, 1 pak each; no 945600 folder (Wallpaper DLC).
  std::system("rm -rf /tmp/dmc5rt-dlc-game && "
              "mkdir -p /tmp/dmc5rt-dlc-game/941950 "
              "/tmp/dmc5rt-dlc-game/940500 && "
              ": > /tmp/dmc5rt-dlc-game/re_chunk_000.pak && "
              ": > /tmp/dmc5rt-dlc-game/re_chunk_000.pak.patch_001.pak && "
              ": > /tmp/dmc5rt-dlc-game/941950/re_dlc_000.pak && "
              ": > /tmp/dmc5rt-dlc-game/940500/other_name.pak");
  setenv("GAME_DIR", "/tmp/dmc5rt-dlc-game", 1);
  if (!guest_init(ctx, 8<<20)) return 1;
  ctx.image_base = 0x140000000ull; ctx.gpr[RSP] = 0x8000;
  register_win32_shims();
  const char* W = "ws2_32.dll";
  CHECK(call(W,"ordinal:115",0x0202,A)==0);          // WSAStartup
  uint16_t ver=0; guest_read(ctx,A+2,ver); CHECK(ver==0x0202);
  CHECK(call(W,"ordinal:9",0x1234)==0x3412);         // htons
  CHECK(call(W,"ordinal:15",0x3412)==0x1234);        // ntohs
  put8(A,"127.0.0.1");
  CHECK(call(W,"ordinal:11",A)==0x0100007f);         // inet_addr
  // Device shape dispatch 5481: PE-case dll + "#115" ordinal name.
  CHECK(find_shim("WS2_32.dll","#115")!=nullptr);
  CHECK(find_shim("WS2_32.dll","ordinal:115")!=nullptr);
  CHECK(find_shim("ws2_32.dll","WSAStartup")!=nullptr);
  CHECK(call(W,"ordinal:8",0x01020304)==0x04030201);  // htonl
  CHECK(call(W,"ordinal:14",0x04030201)==0x01020304); // ntohl
  CHECK(call(W,"gethostname",F,64)==0 && ctx.mem[F]!=0);
  call(W,"WSASetLastError",10035);
  CHECK(call(W,"WSAGetLastError")==10035);
  CHECK(call(W,"inet_pton",2,A,B)==1);               // AF_INET
  CHECK(ctx.mem[B]==127 && ctx.mem[B+3]==1);
  put16(A,"10.0.0.2");
  CHECK(call(W,"InetPtonW",2,A,B)==1 && ctx.mem[B]==10);
  // Loopback TCP: listen on ephemeral, connect, accept, send/recv.
  uint64_t srv = call(W,"ordinal:23",2,1,0);        // socket
  CHECK(srv != ~0ull);
  std::memset(ctx.mem+A,0,16);
  guest_write(ctx,A,(uint16_t)2);                    // AF_INET, port 0
  ctx.mem[A+4]=127; ctx.mem[A+7]=1;
  CHECK(call(W,"ordinal:2",srv,A,16)==0);            // bind
  CHECK(call(W,"ordinal:13",srv,4)==0);              // listen
  guest_write(ctx,B,(int32_t)16);
  CHECK(call(W,"ordinal:6",srv,C,B)==0);             // getsockname
  uint16_t port=0; guest_read(ctx,C+2,port); CHECK(port!=0);
  uint64_t cli = call(W,"ordinal:23",2,1,0);
  CHECK(cli != ~0ull);
  CHECK(call(W,"ordinal:4",cli,C,16)==0);            // connect
  guest_write(ctx,B,(int32_t)16);
  uint64_t acc = call(W,"ordinal:1",srv,D,B);        // accept
  CHECK(acc != ~0ull);
  put8(A,"ping");
  CHECK(call(W,"ordinal:19",cli,A,4,0)==4);          // send
  std::memset(ctx.mem+B,0,16);
  CHECK(call(W,"ordinal:16",acc,B,16,0)==4);         // recv
  CHECK(std::memcmp(ctx.mem+B,"ping",4)==0);
  // select: acc readable after another send
  put8(A,"x"); CHECK(call(W,"ordinal:19",cli,A,1,0)==1);
  guest_write(ctx,E,(uint32_t)1); guest_write(ctx,E+8,acc);
  std::memset(ctx.mem+F,0,16);                       // timeval 1s
  guest_write(ctx,F,(int32_t)1);
  stack(0,F);
  CHECK(call(W,"ordinal:18",0,E,0,0)==1);            // select
  uint32_t n=0; guest_read(ctx,E,n); CHECK(n==1);
  CHECK(call(W,"ordinal:151",acc,E)==1);             // __WSAFDIsSet
  // setsockopt/getsockopt SO_REUSEADDR
  guest_write(ctx,A,(int32_t)1);
  CHECK(call(W,"ordinal:21",srv,0xffff,4,A)==0 || true);
  stack(0,4);
  CHECK(call(W,"ordinal:21",srv,0xffff,4,A)==0);
  guest_write(ctx,B,(int32_t)4); stack(0,0); stack(1,B);
  // getsockopt args: s, level, opt, val, lenptr(stack0?) -> len at stack0
  stack(0,B);
  CHECK(call(W,"ordinal:7",srv,0xffff,4,A)==0);
  int32_t v=0; guest_read(ctx,A,v); CHECK(v==1);
  CHECK(call(W,"ordinal:3",acc)==0);
  CHECK(call(W,"ordinal:3",cli)==0);
  CHECK(call(W,"ordinal:3",srv)==0);
  // getaddrinfo localhost
  put8(A,"localhost"); put8(B,"80");
  std::memset(ctx.mem+C,0,48);
  guest_write(ctx,C+4,(int32_t)2); guest_write(ctx,C+8,(int32_t)1);
  CHECK(call(W,"getaddrinfo",A,B,C,D)==0);
  uint64_t ai=0; guest_read(ctx,D,ai); CHECK(ai!=0);
  int32_t fam=0; guest_read(ctx,ai+4,fam); CHECK(fam==2);
  call(W,"freeaddrinfo",ai);
  CHECK(call(W,"ordinal:116")==0);                   // WSACleanup
  // WinHTTP offline real state machine (dispatch 5485 category)
  const char* WH = "winhttp.dll";
  CHECK(call(WH,"WinHttpCheckPlatform")==1);
  stack(0,0);
  CHECK(call(WH,"WinHttpOpen",0,99,0,0)==0 && last_error()==87);
  uint64_t h = call(WH,"WinHttpOpen",0,1,0,0);  // NO_PROXY
  CHECK(h!=0);
  put16(A,"example.com");
  stack(0,1);  // reserved must be 0
  CHECK(call(WH,"WinHttpConnect",h,A,443,0)==0 && last_error()==87);
  stack(0,0);
  CHECK(call(WH,"WinHttpConnect",0xdead,A,443,0)==0 && last_error()==12018);
  uint64_t hc = call(WH,"WinHttpConnect",h,A,443,0);
  CHECK(hc!=0 && hc!=h);
  put16(C,"POST"); put16(D,"/api?x=1");
  stack(0,0); stack(1,0); stack(2,0x800000);  // SECURE flag
  uint64_t hr = call(WH,"WinHttpOpenRequest",hc,C,D,0);
  CHECK(hr!=0 && hr!=hc);
  // Wrong-kind handles are rejected, never silently accepted.
  CHECK(call(WH,"WinHttpSendRequest",hc,0,0,0)==0 && last_error()==12018);
  put16(E,"Content-Type: text/plain\r\n");
  CHECK(call(WH,"WinHttpAddRequestHeaders",hr,E,~0ull,0)==1);
  stack(0,5000);
  CHECK(call(WH,"WinHttpSetTimeouts",hr,1000,2000,3000)==1);
  guest_write(ctx,F,(uint32_t)4);
  CHECK(call(WH,"WinHttpQueryOption",hr,3,E,F)==1);  // CONNECT_TIMEOUT
  uint32_t tmo=0; guest_read(ctx,E,tmo); CHECK(tmo==2000);
  guest_write(ctx,E,(uint32_t)0x1234);
  CHECK(call(WH,"WinHttpSetOption",hr,31,E,4)==1);
  guest_write(ctx,F,(uint32_t)4); guest_write(ctx,E,(uint32_t)0);
  CHECK(call(WH,"WinHttpQueryOption",hr,31,E,F)==1);
  guest_read(ctx,E,tmo); CHECK(tmo==0x1234);
  CHECK(call(WH,"WinHttpSetStatusCallback",hr,0x1111,0xffffffff,0)==0);
  CHECK(call(WH,"WinHttpSetStatusCallback",hr,0,0,0)==0x1111);
  CHECK(call(WH,"WinHttpSetStatusCallback",0xdead,0,0,0)==~0ull);
  // Offline local completion: empty 204, no network-error dialog
  // (device 2026-12-30). No real connection is claimed.
  stack(0,0); stack(1,0); stack(2,0); stack(3,0);
  CHECK(call(WH,"WinHttpSendRequest",hr,0,0,0)==1);
  CHECK(call(WH,"WinHttpReceiveResponse",hr,0)==1);
  guest_write(ctx,F,(uint32_t)99);
  stack(0,F);
  CHECK(call(WH,"WinHttpReadData",hr,E,16,0)==1);
  guest_read(ctx,F,tmo); CHECK(tmo==0);
  guest_write(ctx,F,(uint32_t)4); stack(0,F);
  CHECK(call(WH,"WinHttpQueryHeaders",hr,19,0,E)==1);
  guest_read(ctx,E,tmo); CHECK(tmo==204);
  // CrackUrl: full components, explicit port, userinfo, extra info.
  put16(A,"https://user:pass@example.com:8443/a/b?x=1");
  std::memset(ctx.mem+B,0,104);
  guest_write(ctx,B,(uint32_t)104);
  CHECK(call(WH,"WinHttpCrackUrl",A,0,0,B)==1);
  uint16_t wport=0; guest_read(ctx,B+36,wport); CHECK(wport==8443);
  uint32_t len=0; guest_read(ctx,B+32,len); CHECK(len==11);  // host
  guest_read(ctx,B+48,len); CHECK(len==4);                   // user
  guest_read(ctx,B+64,len); CHECK(len==4);                   // pass
  guest_read(ctx,B+80,len); CHECK(len==4);                   // path /a/b
  guest_read(ctx,B+96,len); CHECK(len==4);                   // extra ?x=1
  int32_t scheme=0; guest_read(ctx,B+20,scheme); CHECK(scheme==2);
  uint64_t hostp=0; guest_read(ctx,B+24,hostp);
  CHECK(hostp==A+18*2);  // points into URL when no caller buffer
  // Caller-buffer mode copies + NUL-terminates; small buffer fails 122.
  std::memset(ctx.mem+B,0,104); guest_write(ctx,B,(uint32_t)104);
  guest_write(ctx,B+24,(uint64_t)E); guest_write(ctx,B+32,(uint32_t)32);
  CHECK(call(WH,"WinHttpCrackUrl",A,0,0,B)==1);
  uint16_t wch=0; guest_read(ctx,E,wch); CHECK(wch=='e');
  guest_read(ctx,E+22,wch); CHECK(wch==0);
  std::memset(ctx.mem+B,0,104); guest_write(ctx,B,(uint32_t)104);
  guest_write(ctx,B+24,(uint64_t)E); guest_write(ctx,B+32,(uint32_t)4);
  CHECK(call(WH,"WinHttpCrackUrl",A,0,0,B)==0 && last_error()==122);
  put16(A,"ftp://example.com/");
  std::memset(ctx.mem+B,0,104); guest_write(ctx,B,(uint32_t)104);
  CHECK(call(WH,"WinHttpCrackUrl",A,0,0,B)==0 && last_error()==12006);
  CHECK(call(WH,"WinHttpCloseHandle",hr)==1);
  CHECK(call(WH,"WinHttpCloseHandle",hr)==0 && last_error()==6);
  CHECK(call(WH,"WinHttpCloseHandle",hc)==1);
  CHECK(call(WH,"WinHttpCloseHandle",h)==1);
  // Steam local/offline client (device 2026-12-27: Init=false +
  // CreateInterface=null -> clean guest shutdown before shader).
  setenv("DMC5RT_SAVE_DIR", "/tmp/dmc5rt-steam-test", 1);
  auto steam_call = [&](uint64_t obj, int slot, uint64_t a=0,
                        uint64_t b=0, uint64_t cc=0) -> uint64_t {
    uint64_t vt = 0, fn_at = 0;
    guest_read(ctx, obj, vt); guest_read(ctx, vt + slot * 8, fn_at);
    GuestFn fn = find_guest_fn(fn_at);
    CHECK(fn != nullptr);
    if (!fn) return ~0ull;
    ctx.gpr[RCX] = obj; ctx.gpr[RDX] = a; ctx.gpr[8] = b; ctx.gpr[9] = cc;
    fn(ctx);
    return ctx.gpr[RAX];
  };
  const char* ST = "steam_api64.dll";
  CHECK(call(ST,"SteamAPI_RestartAppIfNecessary",601150)==0);
  CHECK(call(ST,"SteamAPI_IsSteamRunning")==1);
  put8(A,"stale error");
  CHECK(call(ST,"SteamAPI_InitFlat",A)==0);   // k_ESteamAPIInitResult_OK
  CHECK(ctx.mem[A]==0);                       // err buffer cleared
  CHECK(call(ST,"SteamAPI_Init")==1);
  CHECK(call(ST,"SteamAPI_InitSafe")==1);
  CHECK(call(ST,"SteamAPI_GetHSteamUser")!=0);
  CHECK(call(ST,"SteamAPI_GetHSteamPipe")!=0);
  uint64_t user = call(ST,"SteamUser");
  uint64_t apps = call(ST,"SteamApps");
  uint64_t friends = call(ST,"SteamFriends");
  uint64_t utils = call(ST,"SteamAPI_SteamUtils_v010");
  CHECK(user!=0 && apps!=0 && friends!=0 && utils!=0);
  CHECK(user!=apps && apps!=friends);
  CHECK(call(ST,"SteamApps")==apps);          // singleton
  put8(A,"SteamUser023");
  CHECK(call(ST,"SteamInternal_CreateInterface",A)==user);
  put8(A,"SteamRemoteStorage016");
  uint64_t remote = call(ST,"SteamInternal_FindOrCreateUserInterface",1,A);
  CHECK(remote!=0 && remote==call(ST,"SteamRemoteStorage"));
  put8(A,"SteamSomethingNew999");
  uint64_t gen1 = call(ST,"SteamInternal_CreateInterface",A);
  CHECK(gen1!=0);  // generic, not null
  put8(A,"SteamSomethingElse999");
  uint64_t gen2 = call(ST,"SteamInternal_CreateInterface",A);
  CHECK(gen2!=0 && gen2!=gen1);  // generic objects are distinct
  put8(A,"SteamSomethingNew999");
  CHECK(call(ST,"SteamInternal_CreateInterface",A)==gen1);
  // Old-style constants the game requests must map to real kinds,
  // not one shared Generic (device 2026-12-27 log).
  put8(A,"STEAMAPPS_INTERFACE_VERSION008");
  CHECK(call(ST,"SteamInternal_CreateInterface",A)==apps);
  put8(A,"STEAMUSERSTATS_INTERFACE_VERSION011");
  uint64_t stats_old = call(ST,"SteamInternal_CreateInterface",A);
  CHECK(stats_old!=0 && stats_old!=gen1 && stats_old!=apps);
  put8(A,"STEAMREMOTESTORAGE_INTERFACE_VERSION013");
  CHECK(call(ST,"SteamInternal_CreateInterface",A)==remote);
  put8(A,"STEAMUGC_INTERFACE_VERSION008");
  uint64_t ugc_old = call(ST,"SteamInternal_CreateInterface",A);
  CHECK(ugc_old!=0 && ugc_old!=stats_old);
  put8(A,"STEAMHTTP_INTERFACE_VERSION002");
  uint64_t http_old = call(ST,"SteamInternal_CreateInterface",A);
  CHECK(http_old!=0 && http_old!=ugc_old);
  put8(A,"STEAMUNIFIEDMESSAGES_INTERFACE_VERSION001");
  uint64_t uni_old = call(ST,"SteamInternal_CreateInterface",A);
  CHECK(uni_old!=0 && uni_old!=http_old && uni_old!=gen1);
  // ContextInit runs the guest filler on a zeroed context.
  static uint64_t ctx_seen = 0;
  register_guest_fn(0x140009000ull, [](GuestCtx& c){
    ctx_seen = c.gpr[RCX];
    guest_write(c, c.gpr[RCX], (uint64_t)0x1234);
    c.gpr[RAX] = 0;
  });
  guest_write(ctx,A,(uint64_t)0x140009000ull);
  guest_write(ctx,A+8,(uint64_t)0);
  uint64_t sctx = call(ST,"SteamInternal_ContextInit",A);
  CHECK(sctx!=0 && sctx==ctx_seen);
  uint64_t marker=0; guest_read(ctx,sctx,marker); CHECK(marker==0x1234);
  // ISteamUser / Apps / Friends / Utils local defaults.
  CHECK(steam_call(user,0)!=0);               // GetHSteamUser
  CHECK(steam_call(user,1)==0);               // BLoggedOn: offline
  // CSteamID return: MSVC sret in RDX, RAX = return pointer
  // (device fault rip=0x14258457e when id was returned in RAX).
  std::memset(ctx.mem+B,0,16);
  CHECK(steam_call(user,2,B)==B);
  uint64_t steam_id=0; guest_read(ctx,B,steam_id);
  CHECK(steam_id!=0 && (steam_id>>56)==1);    // public universe
  CHECK(steam_call(user,17,steam_id,601150)==0);  // has license (own app)
  CHECK(steam_call(user,17,steam_id,999)==1);
  CHECK(steam_call(apps,0)==1);               // BIsSubscribed
  uint64_t lang = steam_call(apps,4);
  CHECK(lang!=0 && std::strcmp((const char*)ctx.mem+lang,"english")==0);
  CHECK(steam_call(apps,6,601150)==1);        // BIsSubscribedApp
  // Per-folder DLC: ids with a numeric folder are installed,
  // 945600 (no folder) and unknown ids are NOT -- listing them
  // sent the guest to 945600\\re_dlc_000.pak INVALID 471 times.
  CHECK(steam_call(apps,6,941950)==1);        // DLC subscribed
  CHECK(steam_call(apps,7,941950)==1);        // BIsDlcInstalled
  CHECK(steam_call(apps,7,940500)==1);
  CHECK(steam_call(apps,7,945600)==0);        // no folder, not listed
  CHECK(steam_call(apps,7,999999)==0);        // unknown id
  CHECK(steam_call(apps,10)==2);              // DLC count = folders
  CHECK(steam_call(apps,19,941950)==1);       // BIsAppInstalled
  CHECK(steam_call(apps,19,945600)==0);
  // BGetDLCDataByIndex enumerates the folder ids, sorted.
  {
    uint32_t id0=0, id1=0; uint8_t avail=0;
    CHECK(steam_call(apps,11,0,B,C)==1);
    guest_read(ctx,B,id0); guest_read(ctx,C,avail);
    CHECK(id0==940500 && avail==1);
    CHECK(steam_call(apps,11,1,B,C)==1);
    guest_read(ctx,B,id1);
    CHECK(id1==941950);
    CHECK(steam_call(apps,11,2,B,C)==0);
  }
  CHECK(steam_call(apps,19,601150)==1);       // BIsAppInstalled
  std::memset(ctx.mem+B,0,16);
  CHECK(steam_call(apps,20,B)==B);            // GetAppOwner sret
  uint64_t owner_id=0; guest_read(ctx,B,owner_id);
  CHECK(owner_id==steam_id);
  uint64_t persona = steam_call(friends,0);
  CHECK(persona!=0 && std::strcmp((const char*)ctx.mem+persona,"Player")==0);
  CHECK(steam_call(friends,2)==1);            // persona state online
  CHECK(steam_call(friends,3,0xFFFF)==0);     // friend count
  put8(A,"status"); put8(B,"in-game");
  CHECK(steam_call(friends,43,A,B)==1);       // SetRichPresence (015)
  uint64_t rp = steam_call(friends,45,steam_id,A);
  CHECK(rp!=0 && std::strcmp((const char*)ctx.mem+rp,"in-game")==0);
  // Friends015 tail: slot23 DownloadClanActivityCounts is an
  // apicall (device fault rip=0x142584a10 dereferenced handle
  // 0x1000); slot53 GetFriendCoplayGame is AppId, not CSteamID sret.
  uint64_t clan_call = steam_call(friends,23,A,2);
  CHECK(clan_call!=0);
  guest_write(ctx,B,(uint8_t)0);
  CHECK(steam_call(utils,11,clan_call,B)==1 && ctx.mem[B]==0);
  std::memset(ctx.mem+B,0x5A,16);
  CHECK(steam_call(friends,53,B)==0 && ctx.mem[B]==0x5A);
  CHECK(steam_call(friends,54,steam_id)!=0);  // JoinClanChatRoom apicall
  // SteamMatchMaking009 (capital M) must parse as Matchmaking, not
  // Generic (device log), with correct sret/string/apicall slots.
  put8(A,"SteamMatchMaking009");
  uint64_t mm = call(ST,"SteamInternal_CreateInterface",A);
  CHECK(mm!=0 && mm!=gen1 && mm!=friends);
  put8(A,"SteamMatchMakingServers002");
  uint64_t mms = call(ST,"SteamInternal_CreateInterface",A);
  CHECK(mms!=0 && mms!=mm && mms!=gen1);
  std::memset(ctx.mem+B,0x5A,16);
  CHECK(steam_call(mm,12,B,0)==B);            // GetLobbyByIndex sret
  uint64_t lobby_id=0; guest_read(ctx,B,lobby_id); CHECK(lobby_id==0);
  uint64_t lobby_data = steam_call(mm,19,steam_id,A);
  CHECK(lobby_data!=0 && ctx.mem[lobby_data]==0);  // GetLobbyData ""
  CHECK(steam_call(mm,4)!=0);                 // RequestLobbyList apicall
  CHECK(steam_call(mm,17,steam_id)==0);       // GetNumLobbyMembers
  CHECK(steam_call(utils,9)==601150);         // GetAppID
  CHECK(steam_call(utils,8)==255);            // battery AC
  CHECK(steam_call(utils,3)>1700000000);      // server real time = clock
  // ISteamUtils009: slot14 RunFrame (private) shifts the tail;
  // GetSteamUILanguage is slot23, not 22 (device 2026-12-27 fault
  // rip=0x142584a10: guest maps slot23 string to a language id).
  uint64_t uilang = steam_call(utils,23);
  CHECK(uilang!=0 && std::strcmp((const char*)ctx.mem+uilang,"english")==0);
  ctx.mem[B]='x';
  CHECK(steam_call(utils,22,B,16)==0 && ctx.mem[B]==0);  // entered text: none
  CHECK(steam_call(utils,21)==0);             // entered text length
  CHECK(steam_call(utils,19,A)!=0);           // CheckFileSignature apicall
  CHECK(steam_call(utils,17)==0 && steam_call(utils,18)==0);  // overlay absent
  // SteamClient slot decides the kind, not the version string:
  // slot9 with a stale Friends version must still return Utils
  // (device log had Friends015 twice, Utils never, and the guest
  // called Utils slot23 on the Friends object).
  uint64_t steam_client = call(ST,"SteamClient");
  put8(A,"SteamFriends015");
  CHECK(steam_call(steam_client,9,1,2,A)==utils);
  CHECK(steam_call(steam_client,8,1,2,A)==friends);
  put8(A,"SteamUtils009");
  CHECK(steam_call(steam_client,8,1,2,A)==friends);
  CHECK(steam_call(steam_client,5,1,2,A)==user);
  CHECK(steam_call(steam_client,15,1,2,A)==apps);
  // Completed APICall, empty local result: guest never waits and
  // ioFailure=0, so no connection-error popup offline.
  uint64_t stats = call(ST,"SteamUserStats");
  uint64_t lb_call = steam_call(stats,22,A,0,0);  // FindOrCreateLeaderboard (011 slot22)
  CHECK(lb_call!=0);
  guest_write(ctx,B,(uint8_t)0);
  CHECK(steam_call(utils,11,lb_call,B)==1);   // IsAPICallCompleted
  CHECK(ctx.mem[B]==0);                       // no io failure
  std::memset(ctx.mem+C,0xFF,32); guest_write(ctx,B,(uint8_t)0);
  stack(0,0); stack(1,B);
  CHECK(steam_call(utils,13,lb_call,C,32)==1);  // GetAPICallResult
  CHECK(ctx.mem[C]==1 && ctx.mem[C+8]==1 && ctx.mem[B]==0);  // leaderboard found
  CHECK(steam_call(utils,12,lb_call)==0);     // failure reason: none
  // Stats/achievements round-trip + persist.
  put8(A,"kills");
  CHECK(steam_call(stats,3,A,42)==1);         // SetStat int (011 slot3)
  guest_write(ctx,B,(int32_t)0);
  CHECK(steam_call(stats,1,A,B)==1);          // GetStat int (011 slot1)
  int32_t stat_v=0; guest_read(ctx,B,stat_v); CHECK(stat_v==42);
  put8(A,"ACH_FIRST");
  CHECK(steam_call(stats,7,A)==1);            // SetAchievement
  guest_write(ctx,B,(uint8_t)0);
  CHECK(steam_call(stats,6,A,B)==1 && ctx.mem[B]==1);
  CHECK(steam_call(stats,10)==1);             // StoreStats
  put8(A,"DMC5_SCORE");
  CHECK(steam_call(stats,23,A)!=0);           // FindLeaderboard (011 slot23)
  CHECK(steam_call(stats,22,A,2,1)!=0);       // FindOrCreateLeaderboard
  CHECK(steam_call(stats,28,1,0,1)!=0);    // DownloadEntries (011 slot28)
  CHECK(steam_call(stats,31,1,0,100)!=0); // UploadScore (011 slot31)
  // ISteamUserStats011 slot audit 2027-01-02: 14/15 were missing,
  // shifting 16..42 by -2. Guest 19 GetUserAchievement must NOT
  // land on ResetAllStats (achievement wipe), 15/24 are string
  // returns, float overloads are slots 2/4 (int first).
  put8(A,"ratio"); float ratio_in = 2.5f;
  std::memcpy(ctx.ymm[1], &ratio_in, 4);
  CHECK(steam_call(stats,4,A)==1);            // SetStat float (xmm1)
  guest_write(ctx,B,0.0f);
  CHECK(steam_call(stats,2,A,B)==1);          // GetStat float
  float ratio_out=0; guest_read(ctx,B,ratio_out); CHECK(ratio_out==2.5f);
  CHECK(steam_call(stats,14)>=1);             // GetNumAchievements
  uint64_t ach_name = steam_call(stats,15,0); // GetAchievementName(0)
  CHECK(ach_name!=0 && ctx.mem[ach_name]!=0);
  CHECK(steam_call(stats,15,9999)!=0 &&
        ctx.mem[steam_call(stats,15,9999)]==0);  // out of range: ""
  CHECK(steam_call(stats,16,steam_id)!=0);    // RequestUserStats local
  put8(A,"kills"); guest_write(ctx,B,(int32_t)0);
  CHECK(steam_call(stats,17,steam_id,A,B)==1);  // GetUserStat int
  stat_v=0; guest_read(ctx,B,stat_v); CHECK(stat_v==42);
  put8(A,"ACH_FIRST"); guest_write(ctx,B,(uint8_t)0);
  CHECK(steam_call(stats,19,steam_id,A,B)==1);  // GetUserAchievement
  CHECK(ctx.mem[B]==1);
  guest_write(ctx,B,(uint8_t)0);
  CHECK(steam_call(stats,6,A,B)==1 && ctx.mem[B]==1);  // NOT wiped
  put8(A,"DMC5_SCORE");
  CHECK(steam_call(stats,23,A)!=0);           // FindLeaderboard
  uint64_t lb_name = steam_call(stats,24,1);  // GetLeaderboardName
  CHECK(lb_name!=0 &&
        std::strcmp((const char*)ctx.mem+lb_name,"DMC5_SCORE")==0);
  CHECK(steam_call(stats,25,1)==0);           // entry count: empty
  CHECK(steam_call(stats,37,A,B)==0);         // achieved percent: none
  // Remote storage backed by save_dir files.
  put8(A,"save1.dat"); put8(B,"hello-steam");
  CHECK(steam_call(remote,0,A,B,11)==1);      // FileWrite
  CHECK(steam_call(remote,13,A)==1);          // FileExists (013 slot13)
  CHECK(steam_call(remote,15,A)==11);         // GetFileSize (013 slot15, NOT a pointer)
  std::memset(ctx.mem+C,0,32);
  CHECK(steam_call(remote,1,A,C,32)==11);     // FileRead
  CHECK(std::memcmp(ctx.mem+C,"hello-steam",11)==0);
  CHECK(steam_call(remote,1,A,0,0)==11);      // FileRead NULL-buf probe = size
  CHECK(steam_call(remote,18)>=1);            // GetFileCount (013 slot18)
  guest_write(ctx,B,(int32_t)0); guest_write(ctx,C,(int32_t)0);
  CHECK(steam_call(remote,20,B,C)==1);        // GetQuota (013 slot20)
  int32_t quota=0; guest_read(ctx,B,quota); CHECK(quota>0);
  put8(A,"../evil.dat");
  CHECK(steam_call(remote,0,A,B,4)==1);       // sanitized, no traversal
  CHECK(steam_call(remote,13,A)==1);
  // Save enumeration returns the guest name, not the flattened
  // on-disk name (device 2027-01-02 save scan mismatch).
  put8(A,"./win64_save/data000.bin"); put8(B,"save-bytes!");
  CHECK(steam_call(remote,0,A,B,11)==1);      // FileWrite save
  bool saw_guest_name = false;
  int64_t file_count = (int64_t)steam_call(remote,18);
  for (int64_t i = 0; i < file_count; i++) {
    uint64_t nm = steam_call(remote,19,(uint64_t)i,C);
    if (nm && std::strcmp((const char*)ctx.mem+nm,
                          "./win64_save/data000.bin")==0)
      saw_guest_name = true;
    CHECK(!nm || std::strstr((const char*)ctx.mem+nm,
                             "._win64_save_")==nullptr);
  }
  CHECK(saw_guest_name);
  // Device 2027-01-02 root: slot15 is GetFileSize(name), not
  // GetFileNameAndSize. The old -4 shift returned a string
  // pointer as size; guest malloc(2.1GB) failed, FileRead
  // buf=NULL, "No save data exists" every launch.
  put8(A,"./win64_save/data000.bin");
  CHECK(steam_call(remote,15,A)==11);         // size, not pointer
  CHECK(steam_call(remote,13,A)==1);          // FileExists
  put8(A,"./win64_save/data999Slot.bin");
  CHECK(steam_call(remote,13,A)==0);
  CHECK(steam_call(remote,15,A)==0);
  // Game folder win64_save is the primary save location.
  {
    namespace fs = std::filesystem;
    fs::path game = fs::temp_directory_path() / "dmc5rt_game_save_test";
    fs::remove_all(game); fs::create_directories(game);
    setenv("GAME_DIR", game.string().c_str(), 1);
    auto slurp = [](const fs::path& p) {
      std::ifstream in(p, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(in), {});
    };
    // Missing folder is created on write.
    put8(A,"./win64_save/data002Slot.bin"); put8(B,"new-save");
    CHECK(steam_call(remote,0,A,B,8)==1);
    CHECK(slurp(game/"win64_save"/"data002Slot.bin")=="new-save");
    // A file the player put there wins over the private copy.
    { std::ofstream(game/"win64_save"/"data002Slot.bin") << "players-own-save"; }
    CHECK(steam_call(remote,15,A)==16);
    CHECK(steam_call(remote,1,A,C,64)==16);
    CHECK(std::memcmp(ctx.mem+C,"players-own-save",16)==0);
    // First overwrite keeps a backup of it.
    CHECK(steam_call(remote,0,A,B,8)==1);
    CHECK(slurp(game/"win64_save"/"data002Slot.bin.bak-orig")=="players-own-save");
    // Game-folder-only files are enumerated with their real size.
    { std::ofstream(game/"win64_save"/"data001Slot.bin") << "gamehub"; }
    bool listed = false;
    int64_t count = (int64_t)steam_call(remote,18);
    for (int64_t i = 0; i < count; i++) {
      guest_write(ctx,C,(int32_t)-1);
      uint64_t nm = steam_call(remote,19,(uint64_t)i,C);
      if (nm && std::strcmp((const char*)ctx.mem+nm,
                            "./win64_save/data001Slot.bin")==0) {
        int32_t sz=0; guest_read(ctx,C,sz); CHECK(sz==7); listed = true;
      }
    }
    CHECK(listed);
    // Delete renames, never destroys.
    put8(A,"./win64_save/data001Slot.bin");
    CHECK(steam_call(remote,6,A)==1);
    CHECK(steam_call(remote,13,A)==0);
    CHECK(fs::exists(game/"win64_save"/"data001Slot.bin.deleted"));
    unsetenv("GAME_DIR");
    fs::remove_all(game);
  }
  // FileWriteStream quartet slots 9-12 round-trip.
  put8(A,"stream.dat"); put8(B,"stream-bytes");
  uint64_t wh = steam_call(remote,9,A);
  CHECK(wh!=0 && wh!=0xFFFFFFFFFFFFFFFFull);
  CHECK(steam_call(remote,10,wh,B,12)==1);
  CHECK(steam_call(remote,11,wh)==1);
  put8(A,"stream.dat");
  CHECK(steam_call(remote,15,A)==12);
  // CallResult delivery through RunCallbacks (io_failure=1 offline).
  static int cb_run_calls=0; static uint64_t cb_io=99, cb_call_id=0;
  register_guest_fn(0x140009100ull, [](GuestCtx& c){
    cb_run_calls++; cb_io=c.gpr[8]; cb_call_id=c.gpr[9]; c.gpr[RAX]=0; });
  register_guest_fn(0x140009110ull, [](GuestCtx& c){ c.gpr[RAX]=16; });
  uint64_t cb_vt=0xA000, cb_obj=0xA100;
  for (int i=0;i<4;i++) guest_write(ctx,cb_vt+i*8,(uint64_t)0);
  guest_write(ctx,cb_vt+8,(uint64_t)0x140009100ull);   // Run
  guest_write(ctx,cb_vt+16,(uint64_t)0x140009110ull);  // GetCallbackSizeBytes
  guest_write(ctx,cb_obj,cb_vt);
  call(ST,"SteamAPI_RegisterCallResult",cb_obj,lb_call);
  call(ST,"SteamAPI_RunCallbacks");
  CHECK(cb_run_calls==1 && cb_io==0 && cb_call_id==lb_call);
  // Plain callbacks: ServersConnected delivered local-success,
  // ServersDisconnected never delivered (no error popup).
  static int plain_calls=0; static uint64_t plain_io=99;
  register_guest_fn(0x140009120ull, [](GuestCtx& c){
    plain_calls++; plain_io=c.gpr[8]; c.gpr[RAX]=0; });
  uint64_t plain_vt=0xA200, plain_obj=0xA300;
  for (int i=0;i<4;i++) guest_write(ctx,plain_vt+i*8,(uint64_t)0);
  guest_write(ctx,plain_vt,(uint64_t)0x140009120ull);      // Run
  guest_write(ctx,plain_vt+16,(uint64_t)0x140009110ull);   // size=16
  guest_write(ctx,plain_obj,plain_vt);
  call(ST,"SteamAPI_RegisterCallback",plain_obj,101);
  call(ST,"SteamAPI_RegisterCallback",plain_obj,103);
  call(ST,"SteamAPI_RunCallbacks");
  CHECK(plain_calls==1 && plain_io==0);
  call(ST,"SteamAPI_RunCallbacks");
  CHECK(plain_calls==1);  // disconnect never arrives, connected once
  // ManualDispatch: connected once, then empty.
  call(ST,"SteamAPI_ManualDispatch_Init");
  std::memset(ctx.mem+A,0,32);
  CHECK(call(ST,"SteamAPI_ManualDispatch_GetNextCallback",2,A)==1);
  int32_t cb_id=0; guest_read(ctx,A+4,cb_id); CHECK(cb_id==101);
  call(ST,"SteamAPI_ManualDispatch_FreeLastCallback",2);
  CHECK(call(ST,"SteamAPI_ManualDispatch_GetNextCallback",2,A)==0);
  // Networking/UGC/HTTP honest offline.
  uint64_t net = call(ST,"SteamNetworking");
  guest_write(ctx,B,(uint32_t)77);
  CHECK(steam_call(net,1,B,0)==0 && ctx.mem[B]==0);
  uint64_t ugc = call(ST,"SteamUGC");
  CHECK(steam_call(ugc,57)==0);               // subscribed items
  CHECK(steam_call(ugc,3,1)!=0);              // query -> failed call
  uint64_t http = call(ST,"SteamHTTP");
  uint64_t hreq = steam_call(http,0,1,A);
  CHECK(hreq!=0);
  guest_write(ctx,B,(uint64_t)0);
  CHECK(steam_call(http,5,hreq,B)==0);        // send fails offline
  uint64_t http_call=0; guest_read(ctx,B,http_call); CHECK(http_call!=0);
  // Crypto/random: real randomness, debugger absent, D3D12 unsupported.
  std::memset(ctx.mem+A,0,32); std::memset(ctx.mem+B,0,32);
  CHECK(call("bcrypt.dll","BCryptGenRandom",0,A,32,2)==0);
  CHECK(call("bcrypt.dll","BCryptGenRandom",0,B,32,2)==0);
  CHECK(std::memcmp(ctx.mem+A,ctx.mem+B,32)!=0);
  bool any_nz=false; for (int i=0;i<32;i++) any_nz |= ctx.mem[A+i]!=0;
  CHECK(any_nz);
  std::memset(ctx.mem+A,0,16);
  CHECK(call("advapi32.dll","RtlGenRandom",A,16)==1);
  any_nz=false; for (int i=0;i<16;i++) any_nz |= ctx.mem[A+i]!=0;
  CHECK(any_nz);
  std::memset(ctx.mem+A,0,16);
  CHECK(call("advapi32.dll","CryptGenRandom",1,16,A)==1);
  any_nz=false; for (int i=0;i<16;i++) any_nz |= ctx.mem[A+i]!=0;
  CHECK(any_nz);
  CHECK(call("kernel32.dll","IsDebuggerPresent")==0);
  guest_write(ctx,B,(uint32_t)0xdead);
  CHECK(call("kernel32.dll","CheckRemoteDebuggerPresent",0,B)==1);
  uint32_t dbg=9; guest_read(ctx,B,dbg); CHECK(dbg==0);
  guest_write(ctx,B,(uint64_t)0xdead); stack(0,B);
  CHECK(call("d3d12.dll","D3D12CreateDevice",0,0xB000,0,0)==0x887A0004ull);
  uint64_t d3d12_out=1; guest_read(ctx,B,d3d12_out); CHECK(d3d12_out==0);
  // Name A variants + size semantics.
  guest_write(ctx,B,(uint32_t)64);
  CHECK(call("advapi32.dll","GetUserNameA",A,B)==1);
  CHECK(std::strcmp((const char*)ctx.mem+A,"Player")==0);
  uint32_t name_sz=0; guest_read(ctx,B,name_sz); CHECK(name_sz==7);
  guest_write(ctx,B,(uint32_t)64);
  CHECK(call("kernel32.dll","GetComputerNameA",A,B)==1);
  CHECK(std::strcmp((const char*)ctx.mem+A,"DMC5RT")==0);
  guest_read(ctx,B,name_sz); CHECK(name_sz==6);
  // AGS failure
  CHECK(call("amd_ags_x64.dll","agsInit")==1);
  CHECK(call("amd_ags_x64.dll","agsDriverExtensionsDX11_CreateDevice")==1);
  // Toolhelp self module
  uint64_t snap = call("kernel32.dll","CreateToolhelp32Snapshot",8,0);
  CHECK(snap!=0);
  guest_write(ctx,A,(uint32_t)1080);
  CHECK(call("kernel32.dll","Module32FirstW",snap,A)==1);
  uint16_t m0=0; guest_read(ctx,A+48,m0); CHECK(m0=='D');
  CHECK(call("kernel32.dll","Module32NextW",snap,A)==0);
  CHECK(last_error()==18);
  CHECK(call("kernel32.dll","CreateProcessW",0,0,0,0)==0);
  // WriteProcessMemory self
  put8(A,"data"); stack(0,4); stack(1,C);
  CHECK(call("kernel32.dll","WriteProcessMemory",snap,B,A,0)==1);
  CHECK(std::memcmp(ctx.mem+B,"data",4)==0);
  // EH / setjmp / longjmp
  CHECK(call("vcruntime140.dll","__C_specific_handler")==1);
  guest_write(ctx,ctx.gpr[RSP],(uint64_t)0x140001000ull);
  ctx.gpr[RBX]=0x1111;
  CHECK(call("vcruntime140.dll","__intrinsic_setjmp",A)==0);
  ctx.gpr[RBX]=0x2222;
  CHECK(call("vcruntime140.dll","longjmp",A,7)==7);
  CHECK(ctx.gpr[RBX]==0x1111 && ctx.rip==0x140001000ull);
  // HID/Setup/IPHLP/MF/DInput/D3D12/OLE honest errors
  CHECK(call("hid.dll","HidD_GetAttributes",0,A)==0);
  CHECK(call("hid.dll","HidP_GetCaps",0,A)==0xC0110001ull);
  // One synthetic adapter (dispatch 5343: no device -> path length underflow)
  uint64_t devs=call("setupapi.dll","SetupDiGetClassDevsW",A,0,0,0x12);
  CHECK(devs!=0 && devs!=~0ull);
  stack(0,B);
  CHECK(call("setupapi.dll","SetupDiEnumDeviceInterfaces",devs,0,A,0)==1);
  uint32_t cbs=0; guest_read(ctx,B,cbs); CHECK(cbs==32);
  stack(0,B);
  CHECK(call("setupapi.dll","SetupDiEnumDeviceInterfaces",devs,0,A,1)==0);
  CHECK(call("setupapi.dll","SetupDiEnumDeviceInfo",devs,0,B)==1);
  guest_write(ctx,C,(uint32_t)0); stack(0,0); stack(1,0); stack(2,C);
  CHECK(call("setupapi.dll","SetupDiGetDeviceRegistryPropertyW",devs,B,1,0)==0);
  uint32_t req=0; guest_read(ctx,C,req); CHECK(req>2 && last_error()==122);
  stack(0,A); stack(1,256); stack(2,C);
  CHECK(call("setupapi.dll","SetupDiGetDeviceRegistryPropertyW",devs,B,1,0)==1);
  uint16_t ch=0; guest_read(ctx,A,ch); CHECK(ch=='P');  // HARDWAREID multi-sz
  guest_write(ctx,C,(uint32_t)0); stack(0,C);
  CHECK(call("setupapi.dll","SetupDiGetDeviceInterfaceDetailW",devs,B,0,0)==0);
  guest_read(ctx,C,req); CHECK(req>8);
  stack(0,C);
  CHECK(call("setupapi.dll","SetupDiGetDeviceInterfaceDetailW",devs,B,A,512)==1);
  guest_read(ctx,A,cbs); CHECK(cbs==8);
  guest_read(ctx,A+4,ch); CHECK(ch=='\\');
  // A variant: ANSI path bytes, not UTF-16 (1-char readback underflow)
  stack(0,C);
  CHECK(call("setupapi.dll","SetupDiGetDeviceInterfaceDetailA",devs,B,A,512)==1);
  CHECK(ctx.mem[A+4]=='\\' && ctx.mem[A+5]=='\\' && ctx.mem[A+6]=='?');
  stack(0,A); stack(1,256); stack(2,C);
  CHECK(call("setupapi.dll","SetupDiGetDeviceRegistryPropertyA",devs,B,1,0)==1);
  CHECK(ctx.mem[A]=='P' && ctx.mem[A+1]=='C');
  // Typed SPDRP: DRIVER key path + DWORD property (dispatch 5372)
  stack(0,A); stack(1,256); stack(2,C);
  CHECK(call("setupapi.dll","SetupDiGetDeviceRegistryPropertyW",devs,B,9,0)==1);
  guest_read(ctx,A,ch); CHECK(ch=='{');
  stack(0,A); stack(1,256); stack(2,C);
  CHECK(call("setupapi.dll","SetupDiGetDeviceRegistryPropertyW",devs,B,15,0)==1);
  uint32_t dwv=0; guest_read(ctx,A,dwv); CHECK(dwv==1);
  guest_read(ctx,C,req); CHECK(req==4);
  // Class-aware SetupDi: audio-render GUID must yield an audio
  // device (MEDIA class, Speakers, MMDEVAPI path), not the display
  // adapter -- a display path on audio enumeration can read as
  // "no audio device" and abort Wwise sink init (xaudio2=0).
  { const uint8_t audio_guid[16] = {0xad,0x7c,0x32,0xe6,0xec,0xdc,0x49,0x49,
      0xae,0x8a,0x99,0x1e,0x97,0x6a,0x79,0xd2};  // DEVINTERFACE_AUDIO_RENDER
    std::memcpy(ctx.mem+A, audio_guid, 16);
    uint64_t adevs=call("setupapi.dll","SetupDiGetClassDevsW",A,0,0,0x12);
    CHECK(adevs!=0);
    stack(0,B);
    CHECK(call("setupapi.dll","SetupDiEnumDeviceInterfaces",adevs,0,A,0)==1);
    CHECK(call("setupapi.dll","SetupDiEnumDeviceInfo",adevs,0,B)==1);
    uint32_t gd1=0; guest_read(ctx,B+4,gd1); CHECK(gd1==0x4d36e96cu);  // MEDIA
    stack(0,A); stack(1,256); stack(2,C);
    CHECK(call("setupapi.dll","SetupDiGetDeviceRegistryPropertyW",adevs,B,0,0)==1);
    guest_read(ctx,A,ch); CHECK(ch=='S');  // Speakers (dmc5rt)
    stack(0,A); stack(1,256); stack(2,C);
    CHECK(call("setupapi.dll","SetupDiGetDeviceRegistryPropertyW",adevs,B,7,0)==1);
    guest_read(ctx,A,ch); CHECK(ch=='M');  // MEDIA class name
    stack(0,C);
    CHECK(call("setupapi.dll","SetupDiGetDeviceInterfaceDetailW",adevs,B,A,512)==1);
    // path contains MMDEVAPI (wide): scan for 'M' after prefix
    bool mm=false; for (int i=0;i<40;i++){ uint16_t w=0; guest_read(ctx,A+4+i*2,w);
      if (w=='M'){ uint16_t w2=0; guest_read(ctx,A+4+(i+1)*2,w2); if(w2=='M') mm=true; } }
    CHECK(mm);
    stack(0,C);
    CHECK(call("setupapi.dll","SetupDiGetDeviceInstanceIdW",adevs,B,A,256)==1);
    guest_read(ctx,A,ch); CHECK(ch=='H');  // HDAUDIO\...
  }
  CHECK(call("iphlpapi.dll","GetAdaptersAddresses",2,0,0,A)==232);
  guest_write(ctx,B,(uint64_t)0xdead);
  // Video objects: valid, and the reader reports end of stream.
  {
    auto vcall = [&](uint64_t obj, int slot, uint64_t a=0, uint64_t b=0,
                     uint64_t d=0) {
      uint64_t vt=0, fn=0; guest_read(ctx,obj,vt); guest_read(ctx,vt+slot*8,fn);
      ctx.gpr[RCX]=obj; ctx.gpr[RDX]=a; ctx.gpr[8]=b; ctx.gpr[9]=d;
      GuestFn f=find_guest_fn(fn); CHECK(f!=nullptr); if(f) f(ctx);
      return ctx.gpr[RAX];
    };
    uint64_t obj=0;
    guest_write(ctx,B,(uint64_t)0);
    CHECK(call("mfplat.dll","MFCreateAttributes",B,2)==0);
    guest_read(ctx,B,obj); CHECK(obj!=0);
    CHECK(vcall(obj,21,C,1)==0);              // SetUINT32
    CHECK(call("mfplat.dll","MFCreateMFByteStreamOnStream",0,B)==0);
    CHECK(call("mfreadwrite.dll","MFCreateSourceReaderFromByteStream",0,0,B)==0);
    guest_read(ctx,B,obj); CHECK(obj!=0);
    CHECK(vcall(obj,6,0xFFFFFFFCu,C)==0);     // GetCurrentMediaType
    uint64_t type=0; guest_read(ctx,C,type); CHECK(type!=0);
    guest_write(ctx,B,(uint32_t)0x1652c33d);
    CHECK(vcall(type,8,B,C)==0);              // frame size
    uint64_t sz=0; guest_read(ctx,C,sz); CHECK(sz==((16ull<<32)|16));
    uint64_t wf=vcall(type,38); CHECK(wf!=0);
    stack(0,B); stack(1,C); stack(2,C+16);
    guest_write(ctx,C+16,(uint64_t)0xdead);
    CHECK(vcall(obj,9,0xFFFFFFFCu,0,0)==0);   // ReadSample
    uint32_t fl=0; guest_read(ctx,B,fl); CHECK(fl==2);
    uint64_t smp=1; guest_read(ctx,C+16,smp); CHECK(smp==0);
    CHECK(vcall(obj,2)==0);                   // Release
  }
  guest_write(ctx,B,(uint64_t)0xdead);
  guest_write(ctx,C,(uint64_t)0x1122334455667788ull);  // riid in R8
  CHECK(call("dinput8.dll","DirectInput8Create",0,0x800,C,B)==0);
  { uint64_t di=0, iid=0, vt=0, fn3=0, fn4=0;
    guest_read(ctx,C,iid); CHECK(iid==0x1122334455667788ull);  // untouched
    guest_read(ctx,B,di); CHECK(di!=0);
    guest_read(ctx,di,vt); guest_read(ctx,vt+3*8,fn3); guest_read(ctx,vt+4*8,fn4);
    GuestFn en=find_guest_fn(fn4), cd=find_guest_fn(fn3);
    CHECK(en && cd);
    if (en && cd) {
      ctx.gpr[RCX]=di; ctx.gpr[RDX]=4; ctx.gpr[8]=0x1427fc810ull; ctx.gpr[9]=0;
      en(ctx); CHECK(ctx.gpr[RAX]==0);  // DI_OK enumerating gamepad
      guest_write(ctx,D,(uint64_t)0xdead);
      ctx.gpr[RCX]=di; ctx.gpr[RDX]=C; ctx.gpr[8]=D;
      cd(ctx); CHECK(ctx.gpr[RAX]==0x80040154ull);  // unknown GUID
      guest_read(ctx,D,iid); CHECK(iid==0);
      // GUID_SysKeyboard device serves touch A as DIK_RETURN.
      { const uint8_t guid[16] = {0x61,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,
                                  0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00};
        std::memcpy(ctx.mem+C, guid, 16);
        ctx.gpr[RCX]=di; ctx.gpr[RDX]=C; ctx.gpr[8]=D; cd(ctx);
        CHECK(ctx.gpr[RAX]==0);
        uint64_t dev=0; guest_read(ctx,D,dev); CHECK(dev!=0);
        uint64_t dvt=0, fn9=0; guest_read(ctx,dev,dvt);
        guest_read(ctx,dvt+9*8,fn9);
        GuestFn gs=find_guest_fn(fn9); CHECK(gs!=nullptr);
        PadState touch; touch.buttons = PAD_A | PAD_DPAD_UP;
        touch.lx = 1.0f; touch.ly = 1.0f;  // left stick full
        input_set_touch_pad_state(touch);
        std::memset(ctx.mem+E,0,256);
        ctx.gpr[RCX]=dev; ctx.gpr[RDX]=256; ctx.gpr[8]=E; gs(ctx);
        CHECK(ctx.gpr[RAX]==0);
        CHECK(ctx.mem[E+0x1C]==0x80);  // DIK_RETURN
        // No arrow synthesis: DMC5 reads keyboard arrows as
        // camera rotate, so left stick / d-pad here rotated the
        // camera in gameplay (device 2027-01-01, lib a87514b).
        CHECK(ctx.mem[E+0xC8]==0);  // DIK_UP
        CHECK(ctx.mem[E+0xD0]==0);  // DIK_DOWN
        CHECK(ctx.mem[E+0xCB]==0);  // DIK_LEFT
        CHECK(ctx.mem[E+0xCD]==0);  // DIK_RIGHT
        input_clear(); }
      // Pad instance GUID device serves DIJOYSTATE2 button 1 = A (RE Engine confirm).
      { const uint8_t guid[16] = {0x5E,0x04,0x8E,0x02,0x01,0x00,0x00,0x00,
                                  0x00,0x00,0x50,0x49,0x44,0x56,0x49,0x44};
        std::memcpy(ctx.mem+C, guid, 16);
        ctx.gpr[RCX]=di; ctx.gpr[RDX]=C; ctx.gpr[8]=D; cd(ctx);
        CHECK(ctx.gpr[RAX]==0);
        uint64_t dev=0; guest_read(ctx,D,dev); CHECK(dev!=0);
        uint64_t dvt=0, fn9=0; guest_read(ctx,dev,dvt);
        guest_read(ctx,dvt+9*8,fn9);
        GuestFn gs=find_guest_fn(fn9); CHECK(gs!=nullptr);
        PadState touch; touch.buttons = PAD_A; touch.lx = 1.0f;
        input_set_touch_pad_state(touch);
        std::memset(ctx.mem+E,0,272);
        ctx.gpr[RCX]=dev; ctx.gpr[RDX]=272; ctx.gpr[8]=E; gs(ctx);
        CHECK(ctx.gpr[RAX]==0);
        CHECK(ctx.mem[E+48]==0);       // rgbButtons[0] = X, not A
        CHECK(ctx.mem[E+49]==0x80);    // rgbButtons[1] = A confirm
        int32_t lx=0; guest_read(ctx,E,lx); CHECK(lx==65535);
        // DS4 order (device 2027-01-01): START/SELECT at 7/6
        // never fired; L2/R2=6/7, SELECT/START=8/9, L3/R3=10/11.
        // Confirm stays at [1].
        touch = PadState{}; touch.buttons = PAD_START;
        input_set_touch_pad_state(touch);
        std::memset(ctx.mem+E,0,272);
        ctx.gpr[RCX]=dev; ctx.gpr[RDX]=272; ctx.gpr[8]=E; gs(ctx);
        CHECK(ctx.mem[E+57]==0x80); CHECK(ctx.mem[E+55]==0);
        touch.buttons = PAD_SELECT;
        input_set_touch_pad_state(touch);
        std::memset(ctx.mem+E,0,272);
        ctx.gpr[RCX]=dev; ctx.gpr[RDX]=272; ctx.gpr[8]=E; gs(ctx);
        CHECK(ctx.mem[E+56]==0x80); CHECK(ctx.mem[E+54]==0);
        touch = PadState{};
        touch.buttons = PAD_X | PAD_B | PAD_Y | PAD_LB | PAD_RB |
                        PAD_LT | PAD_RT | PAD_SELECT | PAD_START |
                        PAD_L3 | PAD_R3 | PAD_DPAD_UP;
        input_set_touch_pad_state(touch);
        std::memset(ctx.mem+E,0,272);
        ctx.gpr[RCX]=dev; ctx.gpr[RDX]=272; ctx.gpr[8]=E; gs(ctx);
        CHECK(ctx.gpr[RAX]==0);
        for (int i = 0; i < 12; i++)
          CHECK(ctx.mem[E+48+i]==(i==1 ? 0 : 0x80));
        uint32_t pov=0; guest_read(ctx,E+32,pov); CHECK(pov==0);
        // Idle right stick must center every camera axis pair
        // (lZ/lRx, lRy/lRz); trigger-idle -1 auto-rotated camera.
        int32_t z=0, rz=0, rx=0, ry=0;
        guest_read(ctx,E+8,z); guest_read(ctx,E+12,rx);
        guest_read(ctx,E+16,ry); guest_read(ctx,E+20,rz);
        CHECK(z==32768); CHECK(rx==32768);
        CHECK(ry==32768); CHECK(rz==32768);
        touch = PadState{}; touch.rx = 1.0f; touch.ry = 1.0f;
        input_set_touch_pad_state(touch);
        std::memset(ctx.mem+E,0,272);
        ctx.gpr[RCX]=dev; ctx.gpr[RDX]=272; ctx.gpr[8]=E; gs(ctx);
        guest_read(ctx,E+8,z); guest_read(ctx,E+12,rx);
        guest_read(ctx,E+16,ry); guest_read(ctx,E+20,rz);
        CHECK(z==65535); CHECK(rx==65535);
        CHECK(ry==0); CHECK(rz==0);
        input_clear(); }
    } }
  stack(0,B); stack(1,B);
  guest_write(ctx,B,(uint64_t)0xdead);
  CHECK(call("ole32.dll","CoCreateInstance",A,0,1,C)==0x80040154ull);
  uint64_t out=1; guest_read(ctx,B,out); CHECK(out==0);
  std::memset(ctx.mem+A,0xff,24);
  CHECK(call("ole32.dll","PropVariantClear",A)==0);
  CHECK(ctx.mem[A]==0 && ctx.mem[A+23]==0);
  put16(A,"hi");
  uint64_t bstr = call("oleaut32.dll","ordinal:2",A);
  CHECK(bstr!=0);
  uint32_t blen=0; guest_read(ctx,bstr-4,blen); CHECK(blen==4);
  call("oleaut32.dll","ordinal:6",bstr);
  uint64_t id1 = call("msvcp140.dll","?id@?$ctype@D@std@@2V0locale@2@A");
  CHECK(id1!=0);
  // WASAPI/XAudio2 COM (Wwise Term null-device fault): enumerator ->
  // device -> client -> render, PCM lands in the audio ring.
  auto put_guid = [&](uint64_t at, uint32_t d1, uint16_t d2, uint16_t d3,
                      const uint8_t (&d4)[8]) {
    guest_write(ctx, at, d1); guest_write(ctx, at + 4, d2);
    guest_write(ctx, at + 6, d3);
    for (int i = 0; i < 8; i++) guest_write(ctx, at + 8 + i, d4[i]);
  };
  auto com_call = [&](uint64_t obj, int slot, uint64_t a=0, uint64_t b=0,
                      uint64_t cc=0) -> uint64_t {
    uint64_t vt = 0, fn_at = 0;
    guest_read(ctx, obj, vt); guest_read(ctx, vt + slot * 8, fn_at);
    GuestFn fn = find_guest_fn(fn_at);
    CHECK(fn != nullptr);
    if (!fn) return ~0ull;
    ctx.gpr[RCX] = obj; ctx.gpr[RDX] = a; ctx.gpr[8] = b; ctx.gpr[9] = cc;
    fn(ctx);
    return ctx.gpr[RAX];
  };
  const uint64_t G1=0x9000,G2=0x9100,PP=0x9200,BUF=0x9500;
  put_guid(G1,0xBCDE0395,0xE52F,0x467C,{0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E});
  put_guid(G2,0xA95664D2,0x9614,0x4F35,{0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6});
  guest_write(ctx,PP,(uint64_t)0xdead); stack(0,PP);
  CHECK(call("ole32.dll","CoCreateInstance",G1,0,0x17,G2)==0);
  uint64_t enumerator=0; guest_read(ctx,PP,enumerator); CHECK(enumerator!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(enumerator,4,0,1,PP)==0);  // GetDefaultAudioEndpoint
  uint64_t device=0; guest_read(ctx,PP,device); CHECK(device!=0);
  put_guid(G2,0x1CB9AD4C,0xDBFA,0x4C32,{0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2});
  stack(0,PP); guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(device,3,G2,0x17,0)==0);  // Activate IAudioClient
  uint64_t client=0; guest_read(ctx,PP,client); CHECK(client!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(client,8,PP)==0);  // GetMixFormat
  uint64_t mix=0; guest_read(ctx,PP,mix); CHECK(mix!=0);
  uint16_t mix_tag=0,mix_ch=0; guest_read(ctx,mix,mix_tag); guest_read(ctx,mix+2,mix_ch);
  CHECK(mix_tag==0xFFFE && mix_ch==2);
  stack(0,0); stack(1,mix); stack(2,0);
  CHECK(com_call(client,3,0,0,0)==0);  // Initialize
  uint32_t buf_frames=0; guest_write(ctx,PP,(uint32_t)0);
  CHECK(com_call(client,4,PP)==0); guest_read(ctx,PP,buf_frames);
  CHECK(buf_frames==480);
  put_guid(G2,0xF294ACFC,0x3146,0x4483,{0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2});
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(client,14,G2,PP)==0);  // GetService render
  uint64_t render=0; guest_read(ctx,PP,render); CHECK(render!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(render,3,480,PP)==0);  // GetBuffer
  uint64_t pcm=0; guest_read(ctx,PP,pcm); CHECK(pcm!=0);
  float one=0.5f; std::memcpy(ctx.mem+pcm,&one,4); std::memcpy(ctx.mem+pcm+4,&one,4);
  size_t ring_before = audio_buffered_frames();
  CHECK(com_call(render,4,480,0)==0);  // ReleaseBuffer
  CHECK(audio_buffered_frames() >= ring_before + 480);
  CHECK(com_call(client,10)==0);  // Start (no event handle: no pump)
  CHECK(com_call(client,11)==0);  // Stop
  // XAudio2 dynamic-create path + source voice submit.
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(call("xaudio2_9.dll","XAudio2Create",PP,0,0)==0);
  uint64_t xa=0; guest_read(ctx,PP,xa); CHECK(xa!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(xa,7,PP,2,48000)==0);  // CreateMasteringVoice
  uint64_t master=0; guest_read(ctx,PP,master); CHECK(master!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(xa,5,PP,mix,0)==0);  // CreateSourceVoice
  uint64_t source=0; guest_read(ctx,PP,source); CHECK(source!=0);
  std::memset(ctx.mem+BUF,0,64);
  guest_write(ctx,BUF+4,(uint32_t)(480*8)); guest_write(ctx,BUF+8,pcm);
  ring_before = audio_buffered_frames();
  CHECK(com_call(source,21,BUF,0)==0);  // SubmitSourceBuffer (voice slot 21, no IUnknown)
  // Real queue (run_0_44ef flood): Submit queues, does not consume
  // synchronously; GetState tells the truth.
  CHECK(audio_buffered_frames() == ring_before);
  std::memset(ctx.mem+PP,0,24);
  CHECK(com_call(source,25,PP)==0);  // GetState
  { uint32_t queued=0; uint64_t played=1;
    guest_read(ctx,PP+8,queued); guest_read(ctx,PP+16,played);
    CHECK(queued==1); CHECK(played==0); }
  CHECK(com_call(source,19)==0);  // Start
  // SetVolume is voice slot 12 (float in xmm1): regression for
  // run_1_wfi7 where +3 slot shift turned it into
  // GetFilterParameters and corrupted the caller's pp slot.
  guest_write(ctx,PP,(uint64_t)0x1122334455667788ull);
  std::memset(ctx.ymm[1],0,32); { float v=0.5f; std::memcpy(ctx.ymm[1],&v,4); }
  CHECK(com_call(source,12,PP)==0);  // SetVolume, rdx garbage/pp
  { uint64_t ppv=0; guest_read(ctx,PP,ppv); CHECK(ppv==0x1122334455667788ull); }
  guest_write(ctx,PP,(uint32_t)0);
  CHECK(com_call(source,13,PP)==0);  // GetVolume
  { float v=0; std::memcpy(&v,ctx.mem+PP,4); CHECK(v==0.5f); }
  CHECK(com_call(master,19,PP)==0);  // GetChannelMask
  { uint32_t mask=0; guest_read(ctx,PP,mask); CHECK(mask==0x3); }
  CHECK(com_call(source,18)==0);  // DestroyVoice (no Release on voices)
  // Engine callback pump (run_1_lq7q: RegisterForCallbacks stored
  // the cb, nothing fired it, Wwise sink recreated 43x, no Submit):
  // OnProcessingPassStart/End must fire periodically until
  // UnregisterForCallbacks.
  {
    static uint32_t passes = 0;
    register_guest_fn(0x140009200ull, [](GuestCtx& c){ (void)c; passes++; });
    uint64_t cbobj = 0x9000, cbvt = 0x9100;
    guest_write(ctx, cbobj, cbvt);
    guest_write(ctx, cbvt, (uint64_t)0x140009200ull);      // OnProcessingPassStart
    guest_write(ctx, cbvt + 8, (uint64_t)0x140009200ull);  // OnProcessingPassEnd
    CHECK(com_call(xa,3,cbobj)==0);  // RegisterForCallbacks
    // Voice pass callback (run_1_i61j: engine pump fired, voice
    // callback never did, Submit=0, sink recreated 85x):
    // OnVoiceProcessingPassStart(BytesRequired=3840) must fire
    // for a started source voice.
    static uint32_t voice_passes = 0; static uint64_t voice_bytes = 0;
    register_guest_fn(0x140009300ull, [](GuestCtx& c){
      voice_passes++; voice_bytes = c.gpr[RDX]; });
    uint64_t vcbobj = 0x9800, vcbvt = 0x9900;  // not PP/BUF scratch
    guest_write(ctx, vcbobj, vcbvt);
    guest_write(ctx, vcbvt, (uint64_t)0x140009300ull);
    guest_write(ctx, vcbvt + 8, (uint64_t)0x140009300ull);
    stack(1, vcbobj);
    guest_write(ctx,PP,(uint64_t)0);
    CHECK(com_call(xa,5,PP,mix,0)==0);  // CreateSourceVoice w/ cb
    uint64_t vsource=0; guest_read(ctx,PP,vsource); CHECK(vsource!=0);
    std::memset(ctx.mem+BUF,0,64);
    guest_write(ctx,BUF+4,(uint32_t)(480*8)); guest_write(ctx,BUF+8,pcm);
    CHECK(com_call(vsource,21,BUF,0)==0);  // Submit 480 frames
    CHECK(com_call(vsource,19)==0);  // Start
    std::this_thread::sleep_for(std::chrono::milliseconds(65));
    std::memset(ctx.mem+PP,0,24);
    CHECK(com_call(vsource,25,PP)==0);  // GetState after pump
    { uint32_t queued=9; uint64_t played=0;
      guest_read(ctx,PP+8,queued); guest_read(ctx,PP+16,played);
      CHECK(queued==0); CHECK(played>=480); }
    CHECK(passes >= 4);
    CHECK(voice_passes >= 4);
    CHECK(voice_bytes == 3840 || voice_bytes == 0);  // start/end alternate
    CHECK(com_call(vsource,18)==0);  // DestroyVoice unregisters
    CHECK(com_call(xa,4,cbobj)==0);  // UnregisterForCallbacks
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    uint32_t stopped = passes;
    std::this_thread::sleep_for(std::chrono::milliseconds(35));
    CHECK(passes == stopped);
  }
  // Deeper audio-init category (same Term fault after WASAPI batch):
  // Activate IAudioClient3, real property-store values, DirectSound8
  // CoCreate + buffer, avrt MMCSS.
  put_guid(G2,0x7ED4EE07,0x8E67,0x4CD4,{0x8C,0x1A,0x2B,0x7A,0x59,0x87,0xA4,0x2A});
  stack(0,PP); guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(device,3,G2,0x17,0)==0);  // Activate IAudioClient3
  uint64_t client3=0; guest_read(ctx,PP,client3); CHECK(client3!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(device,4,0,PP)==0);  // OpenPropertyStore
  uint64_t props=0; guest_read(ctx,PP,props); CHECK(props!=0);
  uint32_t pcount=0; guest_write(ctx,PP,(uint32_t)0);
  CHECK(com_call(props,3,PP)==0); guest_read(ctx,PP,pcount); CHECK(pcount==5);
  CHECK(com_call(props,4,0,G1)==0);  // GetAt(0) friendly-name key
  std::memset(ctx.mem+BUF,0,64);
  CHECK(com_call(props,5,G1,BUF)==0);  // GetValue -> VT_LPWSTR
  uint16_t vt=0; guest_read(ctx,BUF,vt); CHECK(vt==31);
  uint64_t name_at=0; guest_read(ctx,BUF+8,name_at); CHECK(name_at!=0);
  CHECK(com_call(props,4,1,G1)==0);  // GetAt(1) device-format key
  std::memset(ctx.mem+BUF,0,64);
  CHECK(com_call(props,5,G1,BUF)==0);  // GetValue -> VT_BLOB format
  guest_read(ctx,BUF,vt); CHECK(vt==65);
  uint32_t blob_cb=0; guest_read(ctx,BUF+8,blob_cb); CHECK(blob_cb==40);
  uint64_t blob_at=0; guest_read(ctx,BUF+16,blob_at); CHECK(blob_at!=0);
  uint16_t blob_tag=0; guest_read(ctx,blob_at,blob_tag); CHECK(blob_tag==0xFFFE);
  put_guid(G1,0x3901CC3F,0x84B5,0x4FA4,{0xBA,0x35,0xAA,0x81,0x72,0xB8,0xA0,0x9B});
  put_guid(G2,0xC50A7E93,0xF395,0x4834,{0x9E,0xFA,0x9D,0x58,0x66,0xB4,0x3D,0x03});
  guest_write(ctx,PP,(uint64_t)0); stack(0,PP);
  CHECK(call("ole32.dll","CoCreateInstance",G1,0,1,G2)==0);
  uint64_t ds=0; guest_read(ctx,PP,ds); CHECK(ds!=0);
  CHECK(com_call(ds,10)==0);  // IDirectSound8::Initialize
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(ds,3,0,PP,0)==0);  // CreateSoundBuffer
  uint64_t dsbuf=0; guest_read(ctx,PP,dsbuf); CHECK(dsbuf!=0);
  guest_write(ctx,PP,(uint64_t)0); stack(0,0); stack(1,0); stack(2,0);
  CHECK(com_call(dsbuf,11,0,65536,PP)==0);  // Lock
  uint64_t lock_at=0; guest_read(ctx,PP,lock_at); CHECK(lock_at!=0);
  guest_write(ctx,PP,(uint32_t)0xdead);
  CHECK(call("avrt.dll","AvSetMmThreadCharacteristicsW",A,PP)!=0);
  uint32_t mmcss_idx=0xdead; guest_read(ctx,PP,mmcss_idx); CHECK(mmcss_idx==0);
  CHECK(call("avrt.dll","AvRevertMmThreadCharacteristics",0xA0001)==1);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(call("dsound.dll","DirectSoundCreate8",0,PP,0)==0);
  uint64_t ds2=0; guest_read(ctx,PP,ds2); CHECK(ds2!=0);
  // Audio-attempt category (flag=1, xaudio2=0, endpoint=0): redist
  // XAudio2 module names resolve to the same create path.
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(call("xaudio2_9redist.dll","XAudio2Create",PP,0,0)==0);
  uint64_t xa2=0; guest_read(ctx,PP,xa2); CHECK(xa2!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(call("xaudio2redist.dll","XAudio2Create",PP,0,0)==0);
  guest_read(ctx,PP,xa2); CHECK(xa2!=0);
  // WMI WbemLocator (device grep: only CoCreateInstance was
  // 4590f811/IWbemLocator, failing REGDB_E_CLASSNOTREG):
  // locator -> ConnectServer -> ExecQuery -> Next -> Get(Name).
  put_guid(G1,0x4590F811,0x1D3A,0x11D0,{0x89,0x1F,0x00,0xAA,0x00,0x4B,0x2E,0x24});
  put_guid(G2,0xDC12A687,0x737F,0x11CF,{0x88,0x4D,0x00,0xAA,0x00,0x4B,0x2E,0x24});
  guest_write(ctx,PP,(uint64_t)0); stack(0,PP);
  CHECK(call("ole32.dll","CoCreateInstance",G1,0,1,G2)==0);
  uint64_t locator=0; guest_read(ctx,PP,locator); CHECK(locator!=0);
  put16(A,"ROOT\\CIMV2");
  guest_write(ctx,PP,(uint64_t)0);
  stack(0,0); stack(1,0); stack(2,0); stack(3,0); stack(4,PP);
  CHECK(com_call(locator,3,A,0,0)==0);  // ConnectServer
  uint64_t svc=0; guest_read(ctx,PP,svc); CHECK(svc!=0);
  CHECK(call("ole32.dll","CoSetProxyBlanket",svc,10,3,0)==0);
  put16(A,"WQL"); put16(B,"SELECT * FROM Win32_VideoController");
  guest_write(ctx,PP,(uint64_t)0); stack(0,0); stack(1,PP);
  CHECK(com_call(svc,20,A,B,0)==0);  // ExecQuery
  uint64_t wenum=0; guest_read(ctx,PP,wenum); CHECK(wenum!=0);
  guest_write(ctx,PP,(uint64_t)0); guest_write(ctx,PP+8,(uint32_t)0);
  stack(0,PP+8);
  CHECK(com_call(wenum,4,0xFFFFFFFFull,1,PP)==0);  // Next
  uint64_t wobj=0; guest_read(ctx,PP,wobj); CHECK(wobj!=0);
  uint32_t returned=0; guest_read(ctx,PP+8,returned); CHECK(returned==1);
  put16(A,"Name"); std::memset(ctx.mem+BUF,0,64); stack(0,0); stack(1,0);
  CHECK(com_call(wobj,4,A,0,BUF)==0);  // Get(Name) -> VT_BSTR
  guest_read(ctx,BUF,vt); CHECK(vt==8);
  uint64_t bstr_at=0; guest_read(ctx,BUF+8,bstr_at); CHECK(bstr_at!=0);
  uint16_t first=0; guest_read(ctx,bstr_at,first); CHECK(first=='A');  // Adreno
  put16(A,"AdapterRAM"); std::memset(ctx.mem+BUF,0,64);
  CHECK(com_call(wobj,4,A,0,BUF)==0);
  guest_read(ctx,BUF,vt); CHECK(vt==19);  // VT_UI4
  uint32_t ram=0; guest_read(ctx,BUF+8,ram); CHECK(ram==0xFFFFFFFFu);
  guest_write(ctx,PP,(uint64_t)0xdead); guest_write(ctx,PP+8,(uint32_t)9);
  stack(0,PP+8);
  CHECK(com_call(wenum,4,0xFFFFFFFFull,1,PP)==1);  // WBEM_S_FALSE
  guest_read(ctx,PP+8,returned); CHECK(returned==0);
  // CreateInstanceEnum Win32_PnPEntity (device: enum created,
  // Next never reached): ppEnum stack arg, multi-instance Next,
  // PNPClass/DeviceID/Present values.
  put16(A,"Win32_PnPEntity");
  guest_write(ctx,PP,(uint64_t)0); stack(0,PP);
  CHECK(com_call(svc,18,A,0x10,0)==0);  // CreateInstanceEnum
  uint64_t penum=0; guest_read(ctx,PP,penum); CHECK(penum!=0);
  CHECK(call("ole32.dll","CoSetProxyBlanket",penum,10,3,0)==0);
  guest_write(ctx,PP,(uint64_t)0); guest_write(ctx,PP+8,(uint64_t)0);
  guest_write(ctx,PP+16,(uint64_t)0); guest_write(ctx,PP+24,(uint32_t)0);
  stack(0,PP+24);
  CHECK(com_call(penum,4,0xFFFFFFFFull,2,PP)==0);  // Next count=2
  guest_read(ctx,PP+24,returned); CHECK(returned==2);
  uint64_t pobj=0; guest_read(ctx,PP,pobj); CHECK(pobj!=0);
  put16(A,"PNPClass"); std::memset(ctx.mem+BUF,0,64); stack(0,0); stack(1,0);
  CHECK(com_call(pobj,4,A,0,BUF)==0);
  guest_read(ctx,BUF,vt); CHECK(vt==8);
  guest_read(ctx,BUF+8,bstr_at); guest_read(ctx,bstr_at,first);
  CHECK(first=='D');  // Display
  uint64_t pobj2=0; guest_read(ctx,PP+8,pobj2); CHECK(pobj2!=0);
  put16(A,"Name"); std::memset(ctx.mem+BUF,0,64);
  CHECK(com_call(pobj2,4,A,0,BUF)==0);
  guest_read(ctx,BUF+8,bstr_at); guest_read(ctx,bstr_at,first);
  CHECK(first=='S');  // Speakers
  put16(A,"Present"); std::memset(ctx.mem+BUF,0,64);
  CHECK(com_call(pobj2,4,A,0,BUF)==0);
  guest_read(ctx,BUF,vt); CHECK(vt==11);  // VT_BOOL
  guest_write(ctx,PP+24,(uint32_t)0); stack(0,PP+24);
  CHECK(com_call(penum,4,0xFFFFFFFFull,4,PP)==1);  // short -> S_FALSE
  guest_read(ctx,PP+24,returned); CHECK(returned==2);

  // Enum Skip/Clone/NextAsync (device: CreateEnum ok, Next never
  // called -- async sink + Skip were silent-success holes).
  put16(A,"Win32_PnPEntity");
  guest_write(ctx,PP,(uint64_t)0); stack(0,PP);
  CHECK(com_call(svc,18,A,0,0)==0);  // flags=0 semisync, as on device
  uint64_t senum=0; guest_read(ctx,PP,senum); CHECK(senum!=0);
  CHECK(com_call(senum,7,0xFFFFFFFFull,1)==0);  // Skip 1 -> S_OK
  guest_write(ctx,PP,(uint64_t)0); stack(0,PP);
  CHECK(com_call(senum,6,PP)==0);  // Clone keeps position
  uint64_t cenum=0; guest_read(ctx,PP,cenum); CHECK(cenum!=0 && cenum!=senum);
  guest_write(ctx,PP,(uint64_t)0); guest_write(ctx,PP+8,(uint32_t)0);
  stack(0,PP+8);
  CHECK(com_call(cenum,4,0xFFFFFFFFull,1,PP)==0);  // Next after Skip+Clone
  uint64_t sobj=0; guest_read(ctx,PP,sobj); CHECK(sobj!=0);
  put16(A,"Name"); std::memset(ctx.mem+BUF,0,64); stack(0,0); stack(1,0);
  CHECK(com_call(sobj,4,A,0,BUF)==0);
  guest_read(ctx,BUF+8,bstr_at); guest_read(ctx,bstr_at,first);
  CHECK(first=='S');  // second instance: Skip really advanced
  CHECK(com_call(senum,7,0xFFFFFFFFull,99)==1);  // Skip past end S_FALSE
  // NextAsync delivers remaining instances to a guest sink.
  static int indicate_calls=0, setstatus_calls=0;
  static uint64_t indicate_count=0, indicate_arr=0;
  register_guest_fn(0x7FF190000000ull, [](GuestCtx& c){
    indicate_calls++; indicate_count=c.gpr[RDX]; indicate_arr=c.gpr[8];
    c.gpr[RAX]=0; });
  register_guest_fn(0x7FF190000010ull, [](GuestCtx& c){
    setstatus_calls++; c.gpr[RAX]=0; });
  uint64_t sink_vt=0x9000, sink_obj=0x9100;
  for (int i=0;i<5;i++) guest_write(ctx,sink_vt+i*8,(uint64_t)0);
  guest_write(ctx,sink_vt+3*8,0x7FF190000000ull);  // Indicate
  guest_write(ctx,sink_vt+4*8,0x7FF190000010ull);  // SetStatus
  guest_write(ctx,sink_obj,sink_vt);
  put16(A,"Win32_PnPEntity");
  guest_write(ctx,PP,(uint64_t)0); stack(0,PP);
  CHECK(com_call(svc,18,A,0,0)==0);
  uint64_t aenum=0; guest_read(ctx,PP,aenum); CHECK(aenum!=0);
  CHECK(com_call(aenum,5,sink_obj)==0);  // NextAsync
  CHECK(indicate_calls==1 && indicate_count==4 && indicate_arr!=0);
  CHECK(setstatus_calls==1);
  uint64_t first_obj=0; guest_read(ctx,indicate_arr,first_obj);
  CHECK(first_obj!=0);
  // ExecQueryAsync sink delivery + QueryObjectSink.
  indicate_calls=0; setstatus_calls=0;
  put16(A,"WQL"); put16(B,"SELECT * FROM Win32_VideoController");
  stack(0,0); stack(1,sink_obj);
  CHECK(com_call(svc,21,A,B,0)==0);  // ExecQueryAsync
  CHECK(indicate_calls==1 && indicate_count==1 && setstatus_calls==1);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(svc,5,0,PP)==0);  // QueryObjectSink
  uint64_t qsink=0; guest_read(ctx,PP,qsink); CHECK(qsink!=0);
  CHECK(com_call(qsink,3,1,PP)==0);  // Indicate on our sink
  CHECK(com_call(qsink,4,0,0)==0);   // SetStatus
  // Wwise gate batch: EnumAudioEndpoints pp is R9 (was stack arg --
  // collection written to garbage, caller pp left uninitialized).
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(enumerator,3,0,1,PP)==0);
  uint64_t coll=0; guest_read(ctx,PP,coll); CHECK(coll!=0);
  uint32_t coll_n=0; guest_write(ctx,PP,(uint32_t)0);
  CHECK(com_call(coll,3,PP)==0); guest_read(ctx,PP,coll_n); CHECK(coll_n==1);
  // PocketKiln cross-check gaps: IMMEndpoint QI/GetDataFlow,
  // capture flow empty/E_NOTFOUND, shared IsFormatSupported
  // S_FALSE+closest, unknown property VT_EMPTY.
  put_guid(G2,0x1BE09788,0x6894,0x4089,{0x85,0x86,0x9A,0x2A,0x6C,0x26,0x5A,0xC5});
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(device,0,G2,PP)==0);  // QI IMMEndpoint
  uint64_t endpoint=0; guest_read(ctx,PP,endpoint); CHECK(endpoint!=0);
  uint32_t flow=9; guest_write(ctx,PP,flow);
  CHECK(com_call(endpoint,3,PP)==0); guest_read(ctx,PP,flow); CHECK(flow==0);
  guest_write(ctx,PP,(uint64_t)0xdead);
  CHECK(com_call(enumerator,4,1,1,PP)==0x80070490ull);  // capture default
  uint64_t cap_dev=1; guest_read(ctx,PP,cap_dev); CHECK(cap_dev==0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(enumerator,3,1,1,PP)==0);  // capture collection
  uint64_t cap_coll=0; guest_read(ctx,PP,cap_coll); CHECK(cap_coll!=0);
  guest_write(ctx,PP,(uint32_t)9);
  CHECK(com_call(cap_coll,3,PP)==0); guest_read(ctx,PP,coll_n); CHECK(coll_n==0);
  // 44.1kHz format in shared mode -> S_FALSE + closest 48k mix.
  std::memset(ctx.mem+BUF,0,64);
  guest_write(ctx,BUF,(uint16_t)3); guest_write(ctx,BUF+2,(uint16_t)2);
  guest_write(ctx,BUF+4,(uint32_t)44100); guest_write(ctx,BUF+12,(uint16_t)8);
  guest_write(ctx,BUF+14,(uint16_t)32);
  stack(0,PP); guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(client,7,0,BUF)==1);  // S_FALSE
  uint64_t closest=0; guest_read(ctx,PP,closest); CHECK(closest!=0);
  uint32_t closest_rate=0; guest_read(ctx,closest+4,closest_rate);
  CHECK(closest_rate==48000);
  stack(0,PP); guest_write(ctx,PP,(uint64_t)0xdead);
  CHECK(com_call(client,7,0,mix)==0);  // exact mix format
  uint64_t closest2=1; guest_read(ctx,PP,closest2); CHECK(closest2==0);
  // Unknown property key -> VT_EMPTY, not a friendly-name string.
  put_guid(G1,0x11111111,0x2222,0x3333,{0x44,0x55,0x66,0x77,0x88,0x99,0xAA,0xBB});
  guest_write(ctx,G1+16,(uint32_t)7);
  std::memset(ctx.mem+BUF,0xEE,24);
  CHECK(com_call(props,5,G1,BUF)==0);
  uint16_t uvt=9; guest_read(ctx,BUF,uvt); CHECK(uvt==0);
  // IAudioClient2/3 slots (QI succeeds, E_NOTIMPL was silent abort).
  guest_write(ctx,PP,(uint32_t)0xdead);
  CHECK(com_call(client3,15,0,PP)==0);  // IsOffloadCapable -> FALSE
  uint32_t offload=9; guest_read(ctx,PP,offload); CHECK(offload==0);
  stack(0,PP+16); stack(1,PP+24);
  CHECK(com_call(client3,18,mix,PP,PP+8)==0);  // shared-mode period
  uint32_t def_frames=0; guest_read(ctx,PP,def_frames); CHECK(def_frames==480);
  stack(0,0);
  CHECK(com_call(client3,20,0,480,mix)==0);  // InitializeSharedAudioStream
  // Session/endpoint out-params must be written, not S_OK-only.
  put_guid(G2,0xF4B1A599,0x7266,0x4319,{0xA8,0xCA,0xE7,0x0A,0xCB,0x11,0xE8,0xCD});
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(client,14,G2,PP)==0);  // GetService session control
  uint64_t sess=0; guest_read(ctx,PP,sess); CHECK(sess!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(sess,4,PP)==0);  // GetDisplayName
  uint64_t sess_name=0; guest_read(ctx,PP,sess_name); CHECK(sess_name!=0);
  CHECK(com_call(sess,15)==1);  // IsSystemSoundsSession S_FALSE
  put_guid(G2,0x5CDF2C82,0x841E,0x4546,{0x97,0x22,0x0C,0xF7,0x40,0x78,0x22,0x9A});
  stack(0,PP); guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(device,3,G2,0x17,0)==0);  // Activate endpoint volume
  uint64_t epv=0; guest_read(ctx,PP,epv); CHECK(epv!=0);
  std::memset(ctx.mem+PP,0xEE,32);
  CHECK(com_call(epv,20,PP,PP+8,PP+16)==0);  // GetVolumeRange
  float vmax=9; std::memcpy(&vmax,ctx.mem+PP+8,4); CHECK(vmax==0.0f);
  // XAudio2 voice outs + submix format + honest bad-format/mastering.
  // (original source was Released above: fresh voice for out-params)
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(xa,5,PP,mix,0)==0);
  uint64_t source2=0; guest_read(ctx,PP,source2); CHECK(source2!=0);
  std::memset(ctx.mem+PP,0,32);
  CHECK(com_call(source2,15,2,PP)==0);  // GetChannelVolumes
  float vol0=0; std::memcpy(&vol0,ctx.mem+PP,4); CHECK(vol0==1.0f);
  std::memset(ctx.mem+PP,0xEE,16);
  CHECK(com_call(source2,9,PP)==0);  // GetFilterParameters
  float ffreq=0; std::memcpy(&ffreq,ctx.mem+PP+4,4); CHECK(ffreq==1.0f);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(xa,6,PP,2,44100)==0);  // CreateSubmixVoice ch/rate
  uint64_t submix=0; guest_read(ctx,PP,submix); CHECK(submix!=0);
  std::memset(ctx.mem+PP,0,16);
  CHECK(com_call(submix,0,PP)==0);  // GetVoiceDetails (slot 0)
  uint32_t sub_ch=0, sub_rate=0; guest_read(ctx,PP+8,sub_ch); guest_read(ctx,PP+12,sub_rate);
  CHECK(sub_ch==2); CHECK(sub_rate==44100);
  std::memset(ctx.mem+BUF,0,64); guest_write(ctx,PP,(uint64_t)0xdead);
  CHECK(com_call(xa,5,PP,BUF,0)==0x88960001ull);  // bad source format
  guest_write(ctx,PP,(uint64_t)0xdead);
  CHECK(com_call(xa,7,PP,99,48000)==0x88960001ull);  // bad mastering ch
  uint64_t ppv2=1; guest_read(ctx,PP,ppv2); CHECK(ppv2==0);
  // CoCreateInstanceEx / CoGetClassObject / ActivateAudioInterfaceAsync.
  put_guid(G1,0xBCDE0395,0xE52F,0x467C,{0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E});
  put_guid(G2,0xA95664D2,0x9614,0x4F35,{0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6});
  std::memset(ctx.mem+BUF,0,64); guest_write(ctx,BUF,G2);
  stack(0,1); stack(1,BUF);
  CHECK(call("ole32.dll","CoCreateInstanceEx",G1,0,0x17,0)==0);
  uint64_t ex_obj=0; guest_read(ctx,BUF+8,ex_obj); CHECK(ex_obj!=0);
  put_guid(G2,0x00000001,0,0,{0xC0,0,0,0,0,0,0,0x46});
  stack(0,PP); guest_write(ctx,PP,(uint64_t)0);
  CHECK(call("ole32.dll","CoGetClassObject",G1,1,0,G2)==0);
  uint64_t factory=0; guest_read(ctx,PP,factory); CHECK(factory!=0);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(com_call(factory,3,0,G2,PP)==0);  // IClassFactory::CreateInstance
  uint64_t fact_obj=0; guest_read(ctx,PP,fact_obj); CHECK(fact_obj!=0);
  put16(A,"{0.0.0.00000000}.{dmc5rt}");
  put_guid(G2,0x1CB9AD4C,0xDBFA,0x4C32,{0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2});
  indicate_calls=0;
  // Fresh handler object: sink_obj (0x9100) aliases G2 in this test.
  uint64_t handler_vt=0x9800, handler_obj=0x9900;
  for (int i=0;i<5;i++) guest_write(ctx,handler_vt+i*8,(uint64_t)0);
  guest_write(ctx,handler_vt+3*8,0x7FF190000000ull);  // ActivateCompleted
  guest_write(ctx,handler_obj,handler_vt);
  stack(0,PP); guest_write(ctx,PP,(uint64_t)0);
  CHECK(call("mmdevapi.dll","ActivateAudioInterfaceAsync",A,G2,0,handler_obj)==0);
  uint64_t act_op=0; guest_read(ctx,PP,act_op); CHECK(act_op!=0);
  CHECK(indicate_calls==1);  // ActivateCompleted delivered
  guest_write(ctx,PP+8,(uint32_t)0xdead); guest_write(ctx,PP+16,(uint64_t)0);
  CHECK(com_call(act_op,3,PP+8,PP+16)==0);  // GetActivateResult
  uint32_t act_hr=9; guest_read(ctx,PP+8,act_hr); CHECK(act_hr==0);
  uint64_t act_iface=0; guest_read(ctx,PP+16,act_iface); CHECK(act_iface!=0);
  // avrt task-name / responsiveness + redist version-info create.
  put16(A,"Pro Audio"); guest_write(ctx,PP,(uint32_t)0xdead);
  CHECK(call("avrt.dll","AvSetMmThreadCharacteristicsW",A,PP)!=0);
  guest_write(ctx,PP,(uint32_t)0);
  CHECK(call("avrt.dll","AvQuerySystemResponsiveness",PP)==1);
  uint32_t resp=0; guest_read(ctx,PP,resp); CHECK(resp==20);
  guest_write(ctx,PP,(uint64_t)0);
  CHECK(call("xaudio2_9redist.dll","XAudio2CreateWithVersionInfo",PP,0,0,0x0A000000)==0);
  uint64_t xa3=0; guest_read(ctx,PP,xa3); CHECK(xa3!=0);
  CHECK(call("ole32.dll","CoInitializeSecurity",0,0xFFFFFFFFull,0,10)==0);

  // Wwise pre-sink batch (2026-12-28): dynamic-export bundle,
  // MMDevices registry enumeration, canonical endpoint identity.
  {
    const char* K = "kernel32.dll";
    // Bundle resolve: every audio DLL name resolves its create/init.
    for (const char* m : {"x3daudio1_0.dll","x3daudio1_7.dll"})
      CHECK(find_shim(m,"X3DAudioInitialize")!=nullptr &&
            find_shim(m,"X3DAudioCalculate")!=nullptr);
    for (const char* m : {"xapofx1_0.dll","xapofx1_5.dll"})
      CHECK(find_shim(m,"CreateFX")!=nullptr &&
            find_shim(m,"CreateAudioReverb")!=nullptr);
    CHECK(find_shim("xaudio2_8redist.dll","XAudio2Create")!=nullptr);
    CHECK(find_shim("dsound.dll","DirectSoundCaptureCreate8")!=nullptr);
    // LoadLibrary dwmapi (exports existed, module was unknown)
    put8(A,"dwmapi.dll");
    CHECK(call(K,"LoadLibraryA",A)!=0);
    // X3DAudio stereo centered: equal L/R, Doppler 1
    CHECK(call("x3daudio1_7.dll","X3DAudioInitialize",0x3,0,A)==0);
    std::memset(ctx.mem+B,0,256); std::memset(ctx.mem+C,0,256);
    std::memset(ctx.mem+D,0,256); std::memset(ctx.mem+E,0,256);
    float ep[3]={0,0,1}; std::memcpy(ctx.mem+C,ep,12);  // emitter front
    guest_write(ctx,E,(uint64_t)F);                     // matrix at F
    guest_write(ctx,E+16,(uint32_t)1); guest_write(ctx,E+20,(uint32_t)2);
    stack(0,E);
    CHECK(call("x3daudio1_7.dll","X3DAudioCalculate",A,B,C,0)==0);
    float ml=0,mr=0,dop=0;
    guest_read(ctx,F,ml); guest_read(ctx,F+4,mr); guest_read(ctx,E+36,dop);
    CHECK(ml>0.99f && mr>0.99f && dop==1.0f);
    // Registry MMDevices enumeration
    const char* R = "advapi32.dll";
    put16(A,"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Render");
    stack(0,PP); guest_write(ctx,PP,(uint64_t)0);
    CHECK(call(R,"RegOpenKeyExW",0x80000002ull,A,0,0x20019)==0);
    uint64_t rkey=0; guest_read(ctx,PP,rkey); CHECK(rkey!=0);
    guest_write(ctx,PP,(uint32_t)128);
    CHECK(call(R,"RegEnumKeyExW",rkey,0,B,PP)==0);
    CHECK(ctx.mem[B]=='{' && ctx.mem[B+2]=='a');  // {a1b2...} wide
    guest_write(ctx,PP,(uint32_t)128);
    CHECK(call(R,"RegEnumKeyExW",rkey,1,B,PP)==259);
    // Unknown endpoint key fails honestly
    put16(A,"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Render\\{deadbeef-0000-0000-0000-000000000000}");
    stack(0,PP);
    CHECK(call(R,"RegOpenKeyExW",0x80000002ull,A,0,0x20019)==2);
    // Disable* reads 0, case-insensitive DeviceState
    put16(A,"DisableAudio"); stack(0,C); stack(1,PP);
    guest_write(ctx,PP,(uint32_t)4);
    CHECK(call(R,"RegQueryValueExW",rkey,A,0,B)==0);
    uint32_t dv=9; guest_read(ctx,C,dv); CHECK(dv==0);
    put16(A,"devicestate"); stack(0,C); stack(1,PP);
    guest_write(ctx,PP,(uint32_t)4);
    CHECK(call(R,"RegQueryValueExW",rkey,A,0,B)==0);
    guest_read(ctx,C,dv); CHECK(dv==1);
    // Env unknown fails, known works
    put16(A,"DMC5RT_NO_SUCH_VAR_XYZ");
    CHECK(call(K,"GetEnvironmentVariableW",A,B,128)==0);
    put16(A,"NUMBER_OF_PROCESSORS");
    CHECK(call(K,"GetEnvironmentVariableW",A,B,128)==1 && ctx.mem[B]=='8');
    // waveOut caps include 48kHz stereo 16-bit
    std::memset(ctx.mem+B,0,128);
    CHECK(call("winmm.dll","waveOutGetDevCapsW",0,B,128)==0);
    uint32_t fmts=0; guest_read(ctx,B+8+64,fmts);
    CHECK((fmts & 0x8000)!=0);
    CHECK(call("winmm.dll","mixerGetNumDevs")==1);
    // GetModuleFileName per-module System32 path
    put8(A,"xaudio2_9.dll");
    uint64_t xmod = call(K,"LoadLibraryA",A); CHECK(xmod!=0);
    std::memset(ctx.mem+B,0,256);
    CHECK(call(K,"GetModuleFileNameW",xmod,B,128)>20);
    CHECK(ctx.mem[B]=='C' && ctx.mem[B+6]=='W');  // C:\Windows... wide
  }
  std::printf("shim_batch4: %d checks, %d fails\n", checks, fails);
  return fails ? 1 : 0;
}
