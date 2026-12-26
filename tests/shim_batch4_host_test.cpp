// Phase F batch 4: sockets (loopback), offline WinHTTP/Steam, AGS,
// toolhelp, setjmp/longjmp, honest failure codes.
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include <cstdio>
#include <cstring>
#include <string>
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
  // WinHTTP offline honest failure
  uint64_t h = call("winhttp.dll","WinHttpOpen",0,0,0,0);
  CHECK(h!=0);
  uint64_t hc = call("winhttp.dll","WinHttpConnect",h,0,443,0);
  CHECK(hc!=0);
  uint64_t hr = call("winhttp.dll","WinHttpOpenRequest",hc,0,0,0);
  CHECK(hr!=0);
  stack(0,0); stack(1,0); stack(2,0); stack(3,0);
  CHECK(call("winhttp.dll","WinHttpSendRequest",hr,0,0,0)==0);
  CHECK(last_error()==12029);
  CHECK(call("winhttp.dll","WinHttpCheckPlatform")==1);
  put16(A,"https://example.com/path");
  std::memset(ctx.mem+B,0,96);
  CHECK(call("winhttp.dll","WinHttpCrackUrl",A,0,0,B)==1);
  uint16_t p443=0; guest_read(ctx,B+36,p443); CHECK(p443==443);
  CHECK(call("winhttp.dll","WinHttpCloseHandle",hr)==1);
  CHECK(call("winhttp.dll","WinHttpCloseHandle",hr)==0);
  // Steam offline
  CHECK(call("steam_api64.dll","SteamAPI_Init")==0);
  CHECK(call("steam_api64.dll","SteamAPI_IsSteamRunning")==0);
  CHECK(call("steam_api64.dll","SteamInternal_CreateInterface",0)==0);
  call("steam_api64.dll","SteamAPI_RunCallbacks");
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
  CHECK(call("iphlpapi.dll","GetAdaptersAddresses",2,0,0,A)==232);
  guest_write(ctx,B,(uint64_t)0xdead);
  CHECK(call("mfplat.dll","MFCreateMediaType",B)==0x80004001ull);
  uint64_t out=1; guest_read(ctx,B,out); CHECK(out==0);
  guest_write(ctx,B,(uint64_t)0xdead);
  CHECK(call("dinput8.dll","DirectInput8Create",0,0,0,B)==0x80004001ull);
  stack(0,B); stack(1,B);
  guest_write(ctx,B,(uint64_t)0xdead);
  CHECK(call("ole32.dll","CoCreateInstance",A,0,1,C)==0x80040154ull);
  guest_read(ctx,B,out); CHECK(out==0);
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
  std::printf("shim_batch4: %d checks, %d fails\n", checks, fails);
  return fails ? 1 : 0;
}
