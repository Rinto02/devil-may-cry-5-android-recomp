// Phase F batch 3: KERNEL32 file/module + CRT math/heap/stdio/runtime
// + CONCRT queue + DXGI/D3D11 COM prep. Guest FS in a temp root.
#include "dmc5rt/input.h"
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/log.h"
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <string>
using namespace dmc5rt;
extern "C" void recomp_dump_opens();
static GuestCtx ctx;
static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
  std::printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)
static uint64_t call(const char* dll, const char* name, uint64_t a=0,
                     uint64_t b=0, uint64_t c=0, uint64_t d=0) {
  ShimFn fn = find_shim(dll, name);
  if (!fn) { checks++; fails++; std::printf("FAIL missing %s!%s\n", dll, name); return 0; }
  ctx.gpr[RCX]=a; ctx.gpr[RDX]=b; ctx.gpr[8]=c; ctx.gpr[9]=d; fn(ctx);
  return ctx.gpr[RAX];
}
static void stack(int idx, uint64_t v) {
  guest_write(ctx, ctx.gpr[RSP] + 0x28 + idx * 8, v);
}
static void put16(uint64_t at, const char* s) {
  for (size_t i=0;;i++){ guest_write(ctx, at+i*2, (uint16_t)s[i]); if(!s[i]) break; }
}
static void put8(uint64_t at, const char* s) {
  std::memcpy(ctx.mem+at, s, std::strlen(s)+1);
}
static std::string get16(uint64_t at) {
  std::string s; uint16_t v=1;
  for (size_t i=0; guest_read(ctx, at+i*2, v) && v; i++) s.push_back((char)v);
  return s;
}
static void set_d(double v, int reg=0) { std::memcpy(ctx.ymm[reg], &v, 8); }
static double get_d() { double v; std::memcpy(&v, ctx.ymm[0], 8); return v; }
static void set_f(float v, int reg=0) { std::memcpy(ctx.ymm[reg], &v, 4); }
static float get_f() { float v; std::memcpy(&v, ctx.ymm[0], 4); return v; }
enum : uint64_t { A=0x2000,B=0x3000,C=0x4000,D=0x5000,E=0x6000,F=0x7000,
                  G=0x9000,H=0xA000 };
static void guest_thread_fn(GuestCtx& c) {
  uint64_t seen = 0; guest_read(c, 0x6000, seen);
  guest_write(c, 0x6000, seen + 1);
  c.gpr[RAX] = c.gpr[RCX] + 1;
}
int main() {
  setenv("DMC5RT_GUEST_ROOT", "/tmp/dmc5rt-batch3-test", 1);
  std::system("rm -rf /tmp/dmc5rt-batch3-test");
  if (!guest_init(ctx, 8<<20)) return 1;
  ctx.image_base = 0x140000000ull; ctx.gpr[RSP] = 0x8000;
  register_win32_shims();
  const char* K="kernel32.dll";
  const char* M="api-ms-win-crt-math-l1-1-0.dll";
  // Math
  set_d(9.0); call(M,"sqrt"); CHECK(std::fabs(get_d()-3.0)<1e-12);
  set_d(2.0); set_d(10.0,1); call(M,"pow"); CHECK(get_d()==1024.0);
  set_f(0.5f); call(M,"sinf"); CHECK(std::fabs(get_f()-std::sin(0.5f))<1e-6f);
  set_d(12.0); call(M,"frexp",0,E);
  int32_t expv=0; guest_read(ctx,E,expv);
  CHECK(get_d()==0.75 && expv==4);
  set_d(-3.25); call(M,"modf",0,E);
  double ip=0; guest_read(ctx,E,ip); CHECK(get_d()==-0.25 && ip==-3.0);
  // Heap
  const char* HP="api-ms-win-crt-heap-l1-1-0.dll";
  uint64_t p = call(HP,"malloc",64); CHECK(p!=0);
  put8(p,"hello");
  uint64_t p2 = call(HP,"realloc",p,128); CHECK(p2!=0);
  CHECK(std::strcmp((const char*)ctx.mem+p2,"hello")==0);
  uint64_t z = call(HP,"calloc",4,8);
  CHECK(z!=0 && ctx.mem[z]==0 && ctx.mem[z+31]==0);
  call(HP,"free",p2);
  uint64_t lp = call(K,"LocalAlloc",0x40,32);
  CHECK(lp!=0 && ctx.mem[lp]==0);
  CHECK(call(K,"LocalFree",lp)==0);
  CHECK(call(K,"LocalFree",0x1234)==0x1234);
  // VCRUNTIME strings
  put8(A,"hello world"); put8(B,"xyz");
  CHECK(call("vcruntime140.dll","strstr",A,B)==0);
  put8(B,"wor");
  CHECK(call("vcruntime140.dll","strstr",A,B)==A+6);
  CHECK(call("vcruntime140.dll","strchr",A,'o')==A+4);
  CHECK(call("vcruntime140.dll","strrchr",A,'o')==A+7);
  CHECK(call("vcruntime140.dll","memchr",A,'w',11)==A+6);
  put8(B,"hello worle");
  CHECK((int64_t)call("vcruntime140.dll","memcmp",A,B,11)<0);
  // Bounded string scans: unterminated buffer at guest-mem end and
  // unmapped identity pointer stop + return not-found, no host fault.
  put16(A,"hello world"); put16(B,"wor");
  CHECK(call("vcruntime140.dll","wcsstr",A,B)==A+12);
  CHECK(call("vcruntime140.dll","wcschr",A,'o')==A+8);
  CHECK(call("vcruntime140.dll","wcsrchr",A,'o')==A+14);
  uint64_t tail = (8<<20) - 8;
  std::memset(ctx.mem+tail,'x',8);  // no NUL before mem end
  CHECK(call("vcruntime140.dll","strchr",tail,'q')==0);
  CHECK(call("vcruntime140.dll","strrchr",tail,'q')==0);
  put8(B,"qqq");
  CHECK(call("vcruntime140.dll","strstr",tail,B)==0);
  CHECK(call("vcruntime140.dll","memchr",tail,'x',1ull<<40)==0);
  CHECK(call("vcruntime140.dll","memcmp",tail,A,1ull<<40)==0);
  { // identity mode: unmapped page scan stops via mincore probe
    GuestCtx id; id.identity_mem = true; id.mem_size = (size_t)(1ULL<<48);
    ShimFn fn = find_shim("vcruntime140.dll","wcsstr");
    id.gpr[RCX] = 0x00007f0000000000ull; id.gpr[RDX] = 0x00007f0000001000ull;
    fn(id); CHECK(id.gpr[RAX]==0);
    fn = find_shim("vcruntime140.dll","wcschr");
    id.gpr[RCX] = 0x00007f0000000000ull; id.gpr[RDX] = 'x';
    fn(id); CHECK(id.gpr[RAX]==0);
  }
  // Module / proc
  put8(A,"kernel32.dll");
  uint64_t mod = call(K,"LoadLibraryA",A); CHECK(mod!=0);
  put8(B,"CreateFileW");
  uint64_t proc = call(K,"GetProcAddress",mod,B); CHECK(proc!=0);
  CHECK(find_guest_fn(proc)!=nullptr);
  put8(B,"NoSuchExportXYZ");
  CHECK(call(K,"GetProcAddress",mod,B)==0);
  put8(A,"not_a_real_dll_xyz.dll");
  CHECK(call(K,"LoadLibraryA",A)==0);
  CHECK(call(K,"FreeLibrary",mod)==1);
  // Conversions UTF-8 round trip (é = C3 A9)
  put8(A,"caf\xC3\xA9");
  stack(0,B); stack(1,64);
  CHECK(call(K,"MultiByteToWideChar",65001,0,A,~0ull)==5);
  uint16_t ch=0; guest_read(ctx,B+3*2,ch); CHECK(ch==0xE9);
  stack(0,C); stack(1,64); stack(2,0); stack(3,0);
  CHECK(call(K,"WideCharToMultiByte",65001,0,B,~0ull)==6);
  CHECK(std::memcmp(ctx.mem+C,"caf\xC3\xA9",6)==0);
  // System info / version
  call(K,"GetSystemInfo",E);
  uint16_t arch=0; guest_read(ctx,E,arch); CHECK(arch==9);
  uint32_t ncpu=0; guest_read(ctx,E+32,ncpu); CHECK(ncpu>=1);
  std::memset(ctx.mem+E,0,284);
  guest_write(ctx,E,(uint32_t)284);
  guest_write(ctx,E+4,(uint32_t)10);  // want major >= 10
  uint64_t mask = call(K,"VerSetConditionMask",0,2,3);
  CHECK(call(K,"VerifyVersionInfoW",E,2,mask)==1);
  guest_write(ctx,E+4,(uint32_t)11);
  CHECK(call(K,"VerifyVersionInfoW",E,2,mask)==0);
  // RtlGetVersion via ntdll (dispatch 5341: module was 0, proc NOT_FOUND)
  std::memset(ctx.mem+E,0xff,284); guest_write(ctx,E,(uint32_t)284);
  CHECK(call("ntdll.dll","RtlGetVersion",E)==0);
  uint32_t vmaj=0,vbuild=0; guest_read(ctx,E+4,vmaj); guest_read(ctx,E+12,vbuild);
  CHECK(vmaj==10 && vbuild==19045 && ctx.mem[E+20]==0);
  guest_write(ctx,E,(uint32_t)276);
  CHECK(call(K,"GetVersionExW",E)==1);
  CHECK(call(K,"GetVersion")==((19045ull<<16)|10));
  // Wwise gate category (device: no wwise_gate load line, xaudio2=0):
  // GetModuleHandle must NOT mint a base for a never-loaded dynamic
  // audio module; after LoadLibrary it must. ExW + A-version forms.
  put16(A,"xaudio2_9.dll");
  CHECK(call(K,"GetModuleHandleW",A)==0 && call(K,"GetLastError")==126);
  guest_write(ctx,E,(uint64_t)0xdead);
  CHECK(call(K,"GetModuleHandleExW",0,A,E)==0);
  uint64_t ex_out=1; guest_read(ctx,E,ex_out); CHECK(ex_out==0);
  uint64_t xa_mod = call(K,"LoadLibraryW",A); CHECK(xa_mod!=0);
  CHECK(call(K,"GetModuleHandleW",A)==xa_mod);
  guest_write(ctx,E,(uint64_t)0);
  CHECK(call(K,"GetModuleHandleExW",0,A,E)==1);
  guest_read(ctx,E,ex_out); CHECK(ex_out==xa_mod);
  put8(B,"XAudio2Create");
  CHECK(call(K,"GetProcAddress",xa_mod,B)!=0);
  // VerifyVersionInfoA / GetVersionExA EX tail at A offsets (148..).
  std::memset(ctx.mem+E,0,284);
  guest_write(ctx,E,(uint32_t)156); guest_write(ctx,E+4,(uint32_t)10);
  mask = call(K,"VerSetConditionMask",0,2,3);
  CHECK(call(K,"VerifyVersionInfoA",E,2,mask)==1);
  std::memset(ctx.mem+E,0xff,284); guest_write(ctx,E,(uint32_t)156);
  CHECK(call(K,"GetVersionExA",E)==1);
  CHECK(ctx.mem[E+154]==1 && ctx.mem[E+20]==0);  // product=workstation
  // CoInitialize model tracking: changed model is RPC_E_CHANGED_MODE.
  CHECK(call("ole32.dll","CoInitializeEx",0,0)==0);        // multi S_OK
  CHECK(call("ole32.dll","CoInitializeEx",0,0)==1);        // S_FALSE
  CHECK(call("ole32.dll","CoInitializeEx",0,2)==0x80010106ull);
  call("ole32.dll","CoUninitialize"); call("ole32.dll","CoUninitialize");
  CHECK(call("ole32.dll","CoInitialize",0)==0);            // apartment
  call("ole32.dll","CoUninitialize");
  // Dynamic-load category: Win10 system modules a title probes at
  // init must LoadLibrary (exports fail honestly), not MOD_NOT_FOUND.
  for (const char* dll : {"d3dcompiler_47.dll","nvapi64.dll",
                          "xinput1_4.dll","gameinput.dll","dwrite.dll",
                          "crypt32.dll","opengl32.dll","vulkan-1.dll"}) {
    put8(A,dll); CHECK(call(K,"LoadLibraryA",A)!=0);
  }
  put8(A,"d3dcompiler_47.dll"); uint64_t dcmod=call(K,"LoadLibraryA",A);
  put8(B,"D3DCompile"); CHECK(call(K,"GetProcAddress",dcmod,B)!=0);
  guest_write(ctx,E,(uint64_t)0xdead); stack(5,E); stack(6,0);
  CHECK(call("d3dcompiler_47.dll","D3DCompile",0,0,0,0)==0x80004001ull);
  uint64_t pp=1; guest_read(ctx,E,pp); CHECK(pp==0);
  CHECK(call("nvapi64.dll","nvapi_QueryInterface",0x1234)==0);
  // One virtual pad at index 0, driven by the on-screen buttons.
  CHECK(call("xinput1_4.dll","XInputGetState",1,E)==1167);
  { PadState touch; touch.buttons = PAD_A | PAD_START | PAD_RT;
    input_set_touch_pad_state(touch);
    CHECK(call("xinput1_4.dll","XInputGetState",0,E)==0);
    XInputState st{}; guest_read(ctx,E,st);
    CHECK(st.pad.buttons==0x1010 && st.pad.rt==255 && st.pad.lt==0);
    const uint32_t first = st.packet;
    CHECK(call("xinput1_3.dll","ordinal:2",0,E)==0);
    guest_read(ctx,E,st); CHECK(st.packet==first);   // unchanged
    input_clear();
    CHECK(call("xinput1_4.dll","XInputGetState",0,E)==0);
    guest_read(ctx,E,st); CHECK(st.packet==first+1 && st.pad.buttons==0);
    CHECK(call("xinput1_4.dll","XInputGetCapabilities",0,1,E)==0);
    CHECK(call("xinput1_4.dll","XInputSetState",0,E)==0); }
  // winmm scheduler/device surface.
  CHECK(call("winmm.dll","timeBeginPeriod",1)==0);
  CHECK(call("winmm.dll","timeBeginPeriod",0)==97);
  CHECK(call("winmm.dll","timeEndPeriod",1)==0);
  std::memset(ctx.mem+E,0,16);
  CHECK(call("winmm.dll","timeGetDevCaps",E,8)==0);
  uint32_t period_min=0; guest_read(ctx,E,period_min); CHECK(period_min==1);
  CHECK(call("winmm.dll","waveOutGetNumDevs")==1);
  std::memset(ctx.mem+E,0,128);
  CHECK(call("winmm.dll","waveOutGetDevCapsW",0,E,104)==0);
  uint16_t wch=0; guest_read(ctx,E+8+64+4,wch); CHECK(wch==2);
  // D3DKMT synthetic adapter success (dispatch 5372: NOT_SUPPORTED
  // left driver path empty -> normalize underflow)
  put8(A,"gdi32.dll"); uint64_t gmod=call(K,"LoadLibraryA",A); CHECK(gmod!=0);
  put8(B,"D3DKMTOpenAdapterFromDeviceName");
  uint64_t dproc=call(K,"GetProcAddress",gmod,B); CHECK(dproc!=0);
  std::memset(ctx.mem+E,0,64);
  CHECK(call("gdi32.dll","D3DKMTOpenAdapterFromDeviceName",E)==0);
  uint32_t had=0,luid=0; guest_read(ctx,E+8,had); guest_read(ctx,E+16,luid);
  CHECK(had!=0 && luid==0x8250);
  CHECK(call("gdi32.dll","D3DKMTQueryStatistics",E)==0);
  CHECK(call("gdi32.dll","D3DKMTCloseAdapter",E)==0);
  // File round trip through guest root
  put16(A,"save\\slot1.dat");
  stack(0,2); stack(1,0x80); stack(2,0);  // CREATE_ALWAYS
  uint64_t fh = call(K,"CreateFileW",A,0xC0000000ull,0,0);
  CHECK(fh!=~0ull && fh!=0);
  put8(B,"DMC5SAVE");
  CHECK(call(K,"WriteFile",fh,B,8,E)==1);
  uint32_t written=0; guest_read(ctx,E,written); CHECK(written==8);
  CHECK(call(K,"SetFilePointer",fh,0,0,0)==0);
  std::memset(ctx.mem+C,0,16);
  CHECK(call(K,"ReadFile",fh,C,8,E)==1);
  CHECK(std::memcmp(ctx.mem+C,"DMC5SAVE",8)==0);
  CHECK(call(K,"GetFileSize",fh,0)==8);
  CHECK(call(K,"CloseHandle",fh)==1);
  put16(A,"save\\slot1.dat");
  CHECK(call(K,"GetFileAttributesW",A)==0x80);
  put16(A,"save\\missing.dat");
  CHECK(call(K,"GetFileAttributesW",A)==0xffffffffull);
  // Exe-dir read fallback (dispatch #994 configs\runtime.args):
  // file beside the exe is found even when guest root lacks it.
  std::system("mkdir -p /tmp/dmc5rt-exe-dir/configs && "
              "printf '/Wwise/Test\\n' > /tmp/dmc5rt-exe-dir/configs/runtime.args");
  setenv("EXE", "/tmp/dmc5rt-exe-dir/DevilMayCry5.exe", 1);
  put16(A,"configs\\runtime.args");
  stack(0,3); stack(1,0x80); stack(2,0);  // OPEN_EXISTING
  uint64_t afh = call(K,"CreateFileW",A,0x80000000ull,0,0);
  CHECK(afh!=~0ull && afh!=0);
  std::memset(ctx.mem+C,0,16);
  CHECK(call(K,"ReadFile",afh,C,12,E)==1);
  CHECK(std::memcmp(ctx.mem+C,"/Wwise/Test\n",12)==0);
  CHECK(call(K,"CloseHandle",afh)==1);
  unsetenv("EXE");
  // GAME_DIR pak category: pak in game folder (not guest root, not
  // exe dir), case-insensitive component, guest-absolute install
  // prefix stripped, 64-bit size/seek past 2GB via sparse file.
  std::system("mkdir -p /tmp/dmc5rt-game-dir && "
              "printf 'PAKDATA!' > /tmp/dmc5rt-game-dir/re_chunk_000.pak");
  setenv("GAME_DIR", "/tmp/dmc5rt-game-dir", 1);
  put16(A,"re_chunk_000.pak");
  stack(0,3); stack(1,0x80); stack(2,0);
  uint64_t pfh = call(K,"CreateFileW",A,0x80000000ull,0,0);
  CHECK(pfh!=~0ull && pfh!=0);
  std::memset(ctx.mem+C,0,16);
  stack(0,0);  // no OVERLAPPED
  CHECK(call(K,"ReadFile",pfh,C,8,E)==1);
  CHECK(std::memcmp(ctx.mem+C,"PAKDATA!",8)==0);
  CHECK(call(K,"CloseHandle",pfh)==1);
  put16(A,"C:\\Games\\DevilMayCry5\\RE_CHUNK_000.PAK");
  stack(0,3); stack(1,0x80); stack(2,0);
  pfh = call(K,"CreateFileW",A,0x80000000ull,0,0);
  CHECK(pfh!=~0ull && pfh!=0);
  CHECK(call(K,"GetFileSize",pfh,0)==8);
  CHECK(call(K,"CloseHandle",pfh)==1);
  std::system("truncate -s 3000000000 /tmp/dmc5rt-game-dir/big.pak");
  put16(A,"big.pak");
  stack(0,3); stack(1,0x80); stack(2,0);
  pfh = call(K,"CreateFileW",A,0x80000000ull,0,0);
  CHECK(pfh!=~0ull && pfh!=0);
  int64_t bigsz=0;
  CHECK(call(K,"GetFileSizeEx",pfh,E)==1);
  guest_read(ctx,E,bigsz); CHECK(bigsz==3000000000ll);
  guest_write(ctx,E,(int32_t)(2999999992ull>>32));
  CHECK(call(K,"SetFilePointer",pfh,(uint32_t)2999999992ull,E,0)==
        (uint32_t)2999999992ull);
  CHECK(call(K,"CloseHandle",pfh)==1);
  // Write capture: config exists in game folder, WritePrivateProfile
  // must land in guest root (copy-on-write), game file unchanged.
  std::system("printf '[Settings]\\r\\nQuality=Low\\r\\n' > "
              "/tmp/dmc5rt-game-dir/dmc5config.ini");
  setenv("GAME_DIR", "/tmp/dmc5rt-game-dir", 1);
  put16(A,"Settings"); put16(B,"Quality"); put16(C,"High");
  put16(D,"dmc5config.ini");
  CHECK(call(K,"WritePrivateProfileStringW",A,B,C,D)==1);
  put16(C,"Low"); stack(0,64); stack(1,D);
  CHECK(call(K,"GetPrivateProfileStringW",A,B,C,E)==4 && get16(E)=="High");
  {
    std::FILE* gf = std::fopen("/tmp/dmc5rt-game-dir/dmc5config.ini","rb");
    char buf[64] = {}; std::fread(buf,1,63,gf); std::fclose(gf);
    CHECK(std::strstr(buf,"Quality=Low") != nullptr);
    CHECK(std::filesystem::exists(
        "/tmp/dmc5rt-batch3-test/dmc5config.ini"));
  }
  unsetenv("GAME_DIR");
  // Legacy loose layout: no numeric folders, pak at game-folder
  // root, guest opens <appid>\re_dlc_000.pak.
  std::system("rm -rf /tmp/dmc5rt-game-dir/941950 "
              "/tmp/dmc5rt-game-dir/940500 && "
              "printf 'DLCDATA!' > /tmp/dmc5rt-game-dir/re_dlc_000.pak");
  setenv("GAME_DIR", "/tmp/dmc5rt-game-dir", 1);
  put16(A,"945601\\re_dlc_000.pak");
  stack(0,3); stack(1,0x80); stack(2,0);
  pfh = call(K,"CreateFileW",A,0x80000000ull,0,0);
  CHECK(pfh!=~0ull && pfh!=0);
  CHECK(call(K,"GetFileSize",pfh,0)==8);
  CHECK(call(K,"CloseHandle",pfh)==1);
  // Numeric DLC folders (device 2027-01-02 screenshot): each app
  // folder has its own pak, same basename. Resolve per folder,
  // never another folder's pak; missing app folder = INVALID
  // even though a root pak and other DLC folders exist.
  std::system("mkdir -p /tmp/dmc5rt-game-dir/941950 "
              "/tmp/dmc5rt-game-dir/940500 && "
              "printf 'DLC941950!' > "
              "/tmp/dmc5rt-game-dir/941950/re_dlc_000.pak && "
              "printf 'DLC940500!' > "
              "/tmp/dmc5rt-game-dir/940500/other_name.pak");
  put16(A,"941950\\re_dlc_000.pak");
  stack(0,3); stack(1,0x80); stack(2,0);
  pfh = call(K,"CreateFileW",A,0x80000000ull,0,0);
  CHECK(pfh!=~0ull && pfh!=0);
  std::memset(ctx.mem+C,0,16); stack(0,0);
  CHECK(call(K,"ReadFile",pfh,C,10,E)==1);
  CHECK(std::memcmp(ctx.mem+C,"DLC941950!",10)==0);
  CHECK(call(K,"CloseHandle",pfh)==1);
  // Inner pak name differs: single .pak in exact folder serves.
  put16(A,"940500\\re_dlc_000.pak");
  stack(0,3); stack(1,0x80); stack(2,0);
  pfh = call(K,"CreateFileW",A,0x80000000ull,0,0);
  CHECK(pfh!=~0ull && pfh!=0);
  std::memset(ctx.mem+C,0,16); stack(0,0);
  CHECK(call(K,"ReadFile",pfh,C,10,E)==1);
  CHECK(std::memcmp(ctx.mem+C,"DLC940500!",10)==0);
  CHECK(call(K,"CloseHandle",pfh)==1);
  // 945600 has no folder: INVALID, not 941950's or the root pak.
  put16(A,"945600\\re_dlc_000.pak");
  stack(0,3); stack(1,0x80); stack(2,0);
  pfh = call(K,"CreateFileW",A,0x80000000ull,0,0);
  CHECK(pfh==~0ull);
  unsetenv("GAME_DIR");
  // FindFirst/Next
  put16(A,"save\\*.dat");
  uint64_t find = call(K,"FindFirstFileW",A,D);
  CHECK(find!=~0ull);
  CHECK(get16(D+44)=="slot1.dat");
  CHECK(call(K,"FindNextFileW",find,D)==0);
  CHECK(call(K,"FindClose",find)==1);
  // INI profile
  put16(A,"Settings"); put16(B,"Quality"); put16(C,"High");
  put16(D,"config.ini");
  CHECK(call(K,"WritePrivateProfileStringW",A,B,C,D)==1);
  put16(C,"Low"); stack(0,64); stack(1,D);
  uint64_t n = call(K,"GetPrivateProfileStringW",A,B,C,E);
  CHECK(n==4 && get16(E)=="High");
  // INI UTF-16LE BOM + case-insensitive + enumeration (null key /
  // null section double-NUL lists), truncation ret size-1/size-2.
  {
    std::FILE* bf = std::fopen("/tmp/dmc5rt-batch3-test/bom.ini","wb");
    const char* txt = "[Video]\r\n Width = 1920 \r\nHeight=1080\r\n"
                      "; comment\r\n[Audio]\r\nVolume=80\r\n";
    std::fputc(0xFF,bf); std::fputc(0xFE,bf);
    for (const char* q=txt; *q; q++) { std::fputc(*q,bf); std::fputc(0,bf); }
    std::fclose(bf);
    put16(A,"video"); put16(B,"WIDTH"); put16(C,"0"); put16(D,"bom.ini");
    stack(0,64); stack(1,D);
    CHECK(call(K,"GetPrivateProfileStringW",A,B,C,E)==4 && get16(E)=="1920");
    // null key: key names of [Video]
    stack(0,64); stack(1,D);
    uint64_t ln = call(K,"GetPrivateProfileStringW",A,0,C,E);
    CHECK(ln==13 && get16(E)=="Width" && get16(E+12)=="Height");
    uint16_t term=1; guest_read(ctx,E+26,term); CHECK(term==0);
    // null section: section names
    stack(0,64); stack(1,D);
    ln = call(K,"GetPrivateProfileStringW",0,B,C,E);
    CHECK(ln==12 && get16(E)=="Video" && get16(E+12)=="Audio");
    // truncation: single ret size-1, list ret size-2, double NUL kept
    stack(0,3); stack(1,D);
    CHECK(call(K,"GetPrivateProfileStringW",A,B,C,E)==2);
    stack(0,4); stack(1,D);
    CHECK(call(K,"GetPrivateProfileStringW",0,B,C,E)==2);
    guest_read(ctx,E+4,term); CHECK(term==0);
    guest_read(ctx,E+6,term); CHECK(term==0);
    // missing file: default returned
    put16(D,"missing.ini"); stack(0,64); stack(1,D);
    put16(C,"Def");
    CHECK(call(K,"GetPrivateProfileStringW",A,B,C,E)==3 && get16(E)=="Def");
  }
  // ReadFile OVERLAPPED offset seek + update
  {
    put16(A,"save\\slot1.dat");
    stack(0,3); stack(1,0x80); stack(2,0);  // OPEN_EXISTING
    uint64_t fh2 = call(K,"CreateFileW",A,0x80000000ull,0,0);
    CHECK(fh2!=~0ull);
    std::memset(ctx.mem+G,0,32);
    guest_write(ctx,G+16,(uint32_t)4); guest_write(ctx,G+20,(uint32_t)0);
    stack(0,G);
    std::memset(ctx.mem+C,0,16);
    CHECK(call(K,"ReadFile",fh2,C,4,E)==1);
    CHECK(std::memcmp(ctx.mem+C,"SAVE",4)==0);
    uint32_t off=0; guest_read(ctx,G+16,off); CHECK(off==8);
    CHECK(call(K,"CloseHandle",fh2)==1);
  }
  // Pak-load async category: FILE_FLAG_OVERLAPPED read returns
  // ERROR_IO_PENDING, completes on worker, signals OVERLAPPED.hEvent,
  // sets Internal/InternalHigh; GetOverlappedResult reports bytes.
  // (Before: synchronous TRUE, event never signaled -> loader stall.)
  {
    put16(A,"save\\slot1.dat");
    stack(0,3); stack(1,0x40000080); stack(2,0);  // OPEN_EXISTING|OVERLAPPED
    uint64_t fh3 = call(K,"CreateFileW",A,0x80000000ull,0,0);
    CHECK(fh3!=~0ull && fh3!=0);
    uint64_t ev = call(K,"CreateEventW",0,1,0,0);  // manual-reset
    CHECK(ev!=0);
    std::memset(ctx.mem+G,0,32);
    guest_write(ctx,G+16,(uint32_t)4);       // Offset
    guest_write(ctx,G+24,ev);                // hEvent
    stack(0,G);
    std::memset(ctx.mem+C,0,16);
    CHECK(call(K,"ReadFile",fh3,C,4,E)==0);  // pending, not TRUE
    CHECK(call(K,"GetLastError")==997);      // ERROR_IO_PENDING
    CHECK(call(K,"WaitForSingleObject",ev,5000)==0);  // event signaled
    CHECK(std::memcmp(ctx.mem+C,"SAVE",4)==0);
    uint64_t internal=1, ihigh=0;
    guest_read(ctx,G,internal); guest_read(ctx,G+8,ihigh);
    CHECK(internal==0 && ihigh==4);
    std::memset(ctx.mem+E,0,8);
    CHECK(call(K,"GetOverlappedResult",fh3,G,E,1)==1);
    uint32_t got=0; guest_read(ctx,E,got); CHECK(got==4);
    CHECK(call(K,"CancelIo",fh3)==0);  // nothing pending anymore
    CHECK(call(K,"CloseHandle",fh3)==1);
  }
  // stdio fopen/fwrite/fread + vsprintf
  const char* S="api-ms-win-crt-stdio-l1-1-0.dll";
  put8(A,"notes.txt"); put8(B,"w");
  uint64_t fp = call(S,"fopen",A,B); CHECK(fp!=0);
  put8(C,"abc123");
  CHECK(call(S,"fwrite",C,1,6,fp)==6);
  CHECK(call(S,"fclose",fp)==0);
  put8(B,"r");
  fp = call(S,"fopen",A,B); CHECK(fp!=0);
  std::memset(ctx.mem+D,0,16);
  CHECK(call(S,"fread",D,1,6,fp)==6);
  CHECK(std::memcmp(ctx.mem+D,"abc123",6)==0);
  call(S,"fclose",fp);
  put8(A,"hp=%d name=%s pi=%.2f hex=%llx");
  put8(B,"Nero");
  guest_write(ctx,G,(uint64_t)42); guest_write(ctx,G+8,B);
  double pi=3.14159; uint64_t pib; std::memcpy(&pib,&pi,8);
  guest_write(ctx,G+16,pib); guest_write(ctx,G+24,(uint64_t)0xDEAD);
  stack(0,0); stack(1,G);
  call(S,"__stdio_common_vsprintf",0,E,256,A);
  CHECK(std::strcmp((const char*)ctx.mem+E,
                     "hp=42 name=Nero pi=3.14 hex=dead")==0);
  // %s/%S/%hs/%ls/%ws: width of the string argument per MSVC rules.
  {
    put8(B,"narrow"); put16(C,"wide");
    put8(A,"%s|%hs|%ls|%ws|%S");
    const uint64_t na[5]={B,B,C,C,C};
    for(int i=0;i<5;i++) guest_write(ctx,G+8*i,na[i]);
    stack(0,0); stack(1,G);
    call(S,"__stdio_common_vsprintf",0,E,256,A);
    CHECK(std::strcmp((const char*)ctx.mem+E,"narrow|narrow|wide|wide|wide")==0);
    put16(A,"%s|%hs|%ls|%ws|%S");
    const uint64_t wa[5]={C,B,C,C,B};
    for(int i=0;i<5;i++) guest_write(ctx,G+8*i,wa[i]);
    stack(0,0); stack(1,G);
    const char* want="wide|narrow|wide|wide|narrow";
    CHECK(call(S,"__stdio_common_vswprintf",0,E,256,A)==std::strlen(want));
    bool same=true;
    for(size_t i=0;i<=std::strlen(want);i++){
      uint16_t u=0; guest_read(ctx,E+2*i,u); if(u!=(uint8_t)want[i]) same=false; }
    CHECK(same);
  }
  // vswscanf
  put16(A," 17 2.5");
  put16(B,"%d %f");
  guest_write(ctx,G,E); guest_write(ctx,G+8,F);
  stack(0,0); stack(1,G);
  CHECK(call(S,"__stdio_common_vswscanf",0,A,64,B)==2);
  int32_t iv=0; guest_read(ctx,E,iv); CHECK(iv==17);
  float fv=0; guest_read(ctx,F,fv); CHECK(std::fabs(fv-2.5f)<1e-6f);
  // CRT runtime: initterm calls registered guest fn
  register_guest_fn(0x777000, guest_thread_fn);
  guest_write(ctx,G,(uint64_t)0); guest_write(ctx,G+8,(uint64_t)0x777000);
  guest_write(ctx,G+16,(uint64_t)~0ull);
  guest_write(ctx,E,(uint64_t)41);
  call("api-ms-win-crt-runtime-l1-1-0.dll","_initterm",G,G+24);
  uint64_t seen=0; guest_read(ctx,E,seen); CHECK(seen==42);
  // initterm_e: nonzero initializer result stops the table, returns it
  guest_write(ctx,G,(uint64_t)0x777000);  // returns rcx+1
  guest_write(ctx,G+8,(uint64_t)0x777000);
  CHECK(call("api-ms-win-crt-runtime-l1-1-0.dll","_initterm_e",G,G+16)==G+1);
  guest_read(ctx,E,seen); CHECK(seen==43);  // second entry not run
  // unresolved initializer: logged + counted, table continues
  guest_write(ctx,G,(uint64_t)0x140099999ull);
  guest_write(ctx,G+8,(uint64_t)0x777000);
  call("api-ms-win-crt-runtime-l1-1-0.dll","_initterm",G,G+16);
  guest_read(ctx,E,seen); CHECK(seen==44);
  // atexit registration validation + _cexit runs in reverse, once
  CHECK(call("api-ms-win-crt-runtime-l1-1-0.dll","_crt_atexit",0)!=0);
  CHECK(call("api-ms-win-crt-runtime-l1-1-0.dll",
             "_register_onexit_function",G,0)!=0);
  CHECK(call("api-ms-win-crt-runtime-l1-1-0.dll","_crt_atexit",
             0x777000)==0);
  CHECK(call("api-ms-win-crt-runtime-l1-1-0.dll",
             "_register_thread_local_exe_atexit_callback",0x777000)==0);
  call("api-ms-win-crt-runtime-l1-1-0.dll","_cexit");
  guest_read(ctx,E,seen); CHECK(seen==45);  // thread-local NOT run here
  run_thread_local_atexit(ctx);
  guest_read(ctx,E,seen); CHECK(seen==46);
  // onexit table init: zeroed, null rejected
  guest_write(ctx,G,(uint64_t)~0ull);
  CHECK(call("api-ms-win-crt-runtime-l1-1-0.dll",
             "_initialize_onexit_table",G)==0);
  guest_read(ctx,G,seen); CHECK(seen==0);
  CHECK(call("api-ms-win-crt-runtime-l1-1-0.dll",
             "_initialize_onexit_table",0)!=0);
  // exit throws GuestExit
  bool threw=false;
  try { call("api-ms-win-crt-runtime-l1-1-0.dll","exit",7); }
  catch (const GuestExit& e) { threw = e.code==7; }
  CHECK(threw);
  // RaiseException throws GuestException
  threw=false;
  try { call(K,"RaiseException",0xE06D7363,0,0,0); }
  catch (const GuestException& e) { threw = e.code==0xE06D7363; }
  CHECK(threw);
  // Thread create/wait/exit code
  stack(0,0); stack(1,E);
  uint64_t th = call(K,"CreateThread",0,0,0x777000,99);
  CHECK(th!=0);
  CHECK(call(K,"WaitForSingleObject",th,5000)==0);
  CHECK(call(K,"GetExitCodeThread",th,F)==1);
  uint32_t code=0; guest_read(ctx,F,code); CHECK(code==100);
  // SHGetFolderPathW: path buffer is stack arg 0, flags in r9.
  // Regression: shim wrote to r9 (flags=0), returned S_OK, buffer empty.
  stack(0, F);
  CHECK(call("shell32.dll","SHGetFolderPathW",0,0x1C,0,0)==0);
  CHECK(get16(F)=="C:\\Users\\Player\\AppData\\Local");
  stack(0, F);
  CHECK(call("shell32.dll","SHGetFolderPathA",0,0x05,0,0)==0);
  CHECK(std::strcmp((const char*)ctx.mem+F,
                    "C:\\Users\\Player\\Documents")==0);
  // A-variant path APIs (GetProcAddress surface)
  CHECK(call(K,"GetModuleFileNameA",0,F,260)>0);
  CHECK(std::strstr((const char*)ctx.mem+F,"DevilMayCry5.exe")!=nullptr);
  CHECK(call(K,"GetCurrentDirectoryA",260,F)>0);
  CHECK(call(K,"GetTempPathW",260,F)>0 && get16(F).size()>3);
  // Registry/environment path sources never empty (dispatch 5364).
  put16(A,"SystemRoot");
  CHECK(call(K,"GetEnvironmentVariableW",A,F,260)>3);
  CHECK(get16(F)=="C:\\Windows");
  put16(A,"%SystemRoot%\\System32");
  CHECK(call(K,"ExpandEnvironmentStringsW",A,F,260)>10);
  CHECK(get16(F)=="C:\\Windows\\System32");
  stack(0,G);
  CHECK(call("advapi32.dll","RegOpenKeyExW",0,A,0,0)==0);
  uint64_t key=0; guest_read(ctx,G,key); CHECK(key!=0);
  put16(A,"DriverPath"); guest_write(ctx,H,(uint32_t)512);
  stack(0,F); stack(1,H);
  CHECK(call("advapi32.dll","RegQueryValueExW",key,A,0,G)==0);
  CHECK(get16(F).size()>10);
  // Typed CurrentVersion values (device dispatch 5368): ReleaseID and
  // CurrentBuild are short REG_SZ fitting cap 64; UBR is REG_DWORD cap 4.
  // Old shim returned a 114-byte path for all -> MORE_DATA -> empty buffer.
  {
    uint32_t ty=0, sz=0, dw=0;
    put16(A,"ReleaseID"); guest_write(ctx,H,(uint32_t)64);
    stack(0,F); stack(1,H);
    CHECK(call("advapi32.dll","RegQueryValueExW",key,A,0,G)==0);
    guest_read(ctx,G,ty); guest_read(ctx,H,sz);
    CHECK(ty==1 && sz==10 && get16(F)=="22H2");
    put16(A,"CurrentBuild"); guest_write(ctx,H,(uint32_t)64);
    stack(0,F); stack(1,H);
    CHECK(call("advapi32.dll","RegQueryValueExW",key,A,0,G)==0);
    guest_read(ctx,G,ty); guest_read(ctx,H,sz);
    CHECK(ty==1 && sz==12 && get16(F)=="19045");
    put16(A,"UBR"); guest_write(ctx,H,(uint32_t)4);
    stack(0,F); stack(1,H);
    CHECK(call("advapi32.dll","RegQueryValueExW",key,A,0,G)==0);
    guest_read(ctx,G,ty); guest_read(ctx,H,sz); guest_read(ctx,F,dw);
    CHECK(ty==4 && sz==4 && dw==3803);
    // Size-query (data null) and too-small buffer report need, MORE_DATA.
    put16(A,"UBR"); guest_write(ctx,H,(uint32_t)0);
    stack(0,0); stack(1,H);
    CHECK(call("advapi32.dll","RegQueryValueExW",key,A,0,G)==0);
    guest_read(ctx,H,sz); CHECK(sz==4);
    guest_write(ctx,H,(uint32_t)2);
    stack(0,F); stack(1,H);
    CHECK(call("advapi32.dll","RegQueryValueExW",key,A,0,G)==234);
    // A variant: ANSI bytes, need without wide doubling.
    put8(A,"CurrentBuild"); guest_write(ctx,H,(uint32_t)64);
    stack(0,F); stack(1,H);
    CHECK(call("advapi32.dll","RegQueryValueExA",key,A,0,G)==0);
    guest_read(ctx,H,sz);
    CHECK(sz==6 && std::strcmp((const char*)ctx.mem+F,"19045")==0);
    // RegGetValueW stack-arg shape.
    put16(A,"UBR"); guest_write(ctx,H,(uint32_t)4);
    stack(0,G); stack(1,F); stack(2,H);
    CHECK(call("advapi32.dll","RegGetValueW",key,0,A,0)==0);
    guest_read(ctx,G,ty); guest_read(ctx,F,dw);
    CHECK(ty==4 && dw==3803);
  }
  CHECK(call("shell32.dll","SHGetKnownFolderPath",A,0,0,G)==0);
  uint64_t kp=0; guest_read(ctx,G,kp); CHECK(kp!=0 && get16(kp).size()>3);
  put8(A,"configs\\runtime.args");
  CHECK(call(K,"GetFullPathNameA",A,260,F,G)>0);
  CHECK(std::strstr((const char*)ctx.mem+F,"runtime.args")!=nullptr);
  // Suspended thread: no run until ResumeThread, tid agrees.
  guest_write(ctx,0x6000,(uint64_t)0);
  stack(0,4); stack(1,E);  // CREATE_SUSPENDED, id out
  uint64_t sth = call(K,"CreateThread",0,0,0x777000,41);
  CHECK(sth!=0);
  uint32_t stid=0; guest_read(ctx,E,stid); CHECK(stid!=0);
  CHECK(call(K,"WaitForSingleObject",sth,50)==0x102);
  // Real scheduling: affinity/priority on suspended worker stored and
  // applied at launch; unknown handle fails honestly (no phantom entry).
  CHECK(call(K,"SetThreadAffinityMask",sth,1)!=0);
  CHECK(call(K,"SetThreadPriority",sth,-2)==1);
  CHECK(call(K,"GetThreadPriority",sth)==(uint64_t)-2);
  CHECK(call(K,"SetThreadAffinityMask",0xdead,1)==0);
  CHECK(call(K,"SetThreadPriority",0xdead,0)==0);
  CHECK(call(K,"GetThreadPriority",0xdead)==0x7fffffff);
  CHECK(call(K,"SetThreadAffinityMask",sth,0)==0);
  CHECK(call(K,"SwitchToThread")==1);
  CHECK(call(K,"ResumeThread",sth)==1);
  CHECK(call(K,"WaitForSingleObject",sth,5000)==0);
  CHECK(call(K,"GetExitCodeThread",sth,F)==1);
  guest_read(ctx,F,code); CHECK(code==42);
  // WaitForMultipleObjectsEx over events
  uint64_t ev1 = call(K,"CreateEventW",0,1,0,0);
  uint64_t ev2 = call(K,"CreateEventW",0,1,1,0);
  guest_write(ctx,G,ev1); guest_write(ctx,G+8,ev2);
  stack(0,0); stack(1,0);
  CHECK(call(K,"WaitForMultipleObjectsEx",2,G,0,0)==1);
  CHECK(call(K,"WaitForMultipleObjectsEx",2,G,1,0)==0x102);
  // DuplicateHandle shares event state
  stack(0,0); stack(1,0); stack(2,2);  // access, inherit, options
  CHECK(call(K,"DuplicateHandle",~0ull,ev1,~0ull,F)==1);  // out in R9
  uint64_t dup=0; guest_read(ctx,F,dup); CHECK(dup!=0 && dup!=ev1);
  CHECK(call(K,"SetEvent",dup)==1);
  CHECK(call(K,"WaitForSingleObject",ev1,0)==0);
  // CONCRT queue FIFO
  const char* CC="concrt140.dll";
  call(CC,"??0_Concurrent_queue_base_v4@details@Concurrency@@IEAA@_K@Z",H,8);
  CHECK(call(CC,"?_Internal_empty@_Concurrent_queue_base_v4@details@Concurrency@@IEBA_NXZ",H)==1);
  guest_write(ctx,E,(uint64_t)111);
  call(CC,"?_Internal_push@_Concurrent_queue_base_v4@details@Concurrency@@IEAAXPEBX@Z",H,E);
  guest_write(ctx,E,(uint64_t)222);
  call(CC,"?_Internal_push@_Concurrent_queue_base_v4@details@Concurrency@@IEAAXPEBX@Z",H,E);
  CHECK(call(CC,"?_Internal_pop_if_present@_Concurrent_queue_base_v4@details@Concurrency@@IEAA_NPEAX@Z",H,F)==1);
  uint64_t qv=0; guest_read(ctx,F,qv); CHECK(qv==111);
  CHECK(call(CC,"?_Internal_pop_if_present@_Concurrent_queue_base_v4@details@Concurrency@@IEAA_NPEAX@Z",H,F)==1);
  guest_read(ctx,F,qv); CHECK(qv==222);
  CHECK(call(CC,"?_Internal_pop_if_present@_Concurrent_queue_base_v4@details@Concurrency@@IEAA_NPEAX@Z",H,F)==0);
  // DXGI factory + adapter + D3D11 device/context/swapchain COM
  // IID_ID3D11Device / IID_IDXGIFactory1 in guest memory
  auto put_guid=[&](uint64_t at, uint32_t d1, uint16_t d2, uint16_t d3,
                    const uint8_t d4[8]){
    guest_write(ctx,at,d1); guest_write(ctx,at+4,d2); guest_write(ctx,at+6,d3);
    std::memcpy(ctx.mem+at+8,d4,8);
  };
  const uint8_t f1d4[8]={0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87};
  put_guid(A,0x770aae78,0xf26f,0x4dba,f1d4);
  CHECK(call("dxgi.dll","CreateDXGIFactory1",A,E)==0);
  uint64_t factory=0; guest_read(ctx,E,factory); CHECK(factory!=0);
  auto com_call=[&](uint64_t obj, int slot, uint64_t a=0, uint64_t b=0,
                    uint64_t c=0, uint64_t d=0){
    uint64_t vt=0; guest_read(ctx,obj,vt);
    uint64_t target=0; guest_read(ctx,vt+slot*8,target);
    GuestFn fn=find_guest_fn(target);
    if(!fn){ checks++; fails++; std::printf("FAIL com slot %d\n",slot); return (uint64_t)0; }
    ctx.gpr[RCX]=obj; ctx.gpr[RDX]=a; ctx.gpr[8]=b; ctx.gpr[9]=c;
    stack(0,d); fn(ctx); return ctx.gpr[RAX];
  };
  CHECK(com_call(factory,13)==1);            // IsCurrent
  CHECK(com_call(factory,7,0,F)==0);         // EnumAdapters(0)
  uint64_t adapter=0; guest_read(ctx,F,adapter); CHECK(adapter!=0);
  CHECK(com_call(factory,7,1,F)==0x887A0002u);  // no second adapter
  std::memset(ctx.mem+G,0,512);
  CHECK(com_call(adapter,10,G)==0);          // GetDesc1
  CHECK(get16(G).rfind("Adreno 825",0)==0);
  uint32_t vendor=0; guest_read(ctx,G+256,vendor); CHECK(vendor==0x5143);
  // D3D11CreateDevice: levels [11_0], sdk 7
  guest_write(ctx,A,(uint32_t)0xb000);
  stack(0,A); stack(1,1); stack(2,7); stack(3,E); stack(4,F); stack(5,G);
  CHECK(call("d3d11.dll","D3D11CreateDevice",0,1,0,0)==0);
  uint64_t device=0, context=0; uint32_t level=0;
  guest_read(ctx,E,device); guest_read(ctx,G,context); guest_read(ctx,F,level);
  CHECK(device!=0 && context!=0 && level==0xb000);
  CHECK(com_call(device,37)==0xb000);        // GetFeatureLevel (IUnknown+34)
  CHECK(com_call(device,39)==0);             // GetDeviceRemovedReason
  // CreateBuffer(desc, init, ppBuffer) slot 3 -> real child object
  std::memset(ctx.mem+A,0,64);
  guest_write(ctx,A,(uint32_t)4096);  // ByteWidth
  CHECK(com_call(device,3,A,0,F)==0);  // ppBuffer is r9, not r8
  uint64_t buffer=0; guest_read(ctx,F,buffer); CHECK(buffer!=0);
  CHECK(com_call(buffer,3,E)==0);            // child GetDevice
  uint64_t dev3=0; guest_read(ctx,E,dev3); CHECK(dev3==device);
  // CheckFormatSupport / CheckFeatureSupport fill outs
  guest_write(ctx,E,(uint32_t)0);
  CHECK(com_call(device,29,28,E)==0);
  uint32_t sup=0; guest_read(ctx,E,sup); CHECK(sup!=0);
  std::memset(ctx.mem+E,0xff,32);
  CHECK(com_call(device,33,0,E,32)==0); CHECK(ctx.mem[E]==1);  // THREADING TRUE
  // Context Map slot 14 fills pData; void draw slot is no-op S_OK.
  // Map(this,res,sub,type,flags,pMapped): flags is the 5th arg
  // (stack0), pMapped the 6th (stack1) -- device run_14 proved
  // reading stack0 as pMapped fails every fake Map E_INVALIDARG.
  std::memset(ctx.mem+E,0,24);
  stack(1,E);
  CHECK(com_call(context,14,buffer,0,2,0)==0);
  uint64_t pdata=0; guest_read(ctx,E,pdata); CHECK(pdata!=0);
  CHECK(com_call(context,13,3,0)==0);        // Draw void no-op
  CHECK(com_call(context,3,F)==0);           // context GetDevice
  uint64_t dev2=0; guest_read(ctx,F,dev2); CHECK(dev2==device);
  // SwapChain via factory slot 10
  std::memset(ctx.mem+A,0,72);
  guest_write(ctx,A,(uint32_t)1280); guest_write(ctx,A+4,(uint32_t)720);
  guest_write(ctx,A+40,(uint32_t)2);
  CHECK(com_call(factory,10,device,A,F)==0);
  uint64_t swap=0; guest_read(ctx,F,swap); CHECK(swap!=0);
  uint64_t before=0;
  CHECK(com_call(swap,17,E)==0); guest_read(ctx,E,before);
  CHECK(com_call(swap,8,1,0)==0);            // Present
  CHECK(com_call(swap,17,E)==0);
  uint32_t after=0; guest_read(ctx,E,after);
  CHECK(after==(uint32_t)before+1);
  std::memset(ctx.mem+G,0,72);
  CHECK(com_call(swap,12,G)==0);             // GetDesc
  uint32_t sw=0; guest_read(ctx,G,sw); CHECK(sw==1280);
  CHECK(com_call(swap,9,0,A,F)==0);          // GetBuffer -> child object
  uint64_t back=0; guest_read(ctx,F,back); CHECK(back!=0);
  std::memset(ctx.mem+G,0,64);
  CHECK(com_call(back,10,G)==0);             // Tex2D GetDesc slot10
  uint32_t bbw=0,bbh=0,bbf=0; guest_read(ctx,G,bbw);
  guest_read(ctx,G+4,bbh); guest_read(ctx,G+16,bbf);
  CHECK(bbw==1280&&bbh==720);
  guest_write(ctx,G,(uint32_t)99); CHECK(com_call(back,7,G)==0);  // GetType
  uint32_t dim=0; guest_read(ctx,G,dim); CHECK(dim==3);  // TEXTURE2D
  CHECK(com_call(device,9,back,0,F)==0);     // RTV from backbuffer
  uint64_t rtvbb=0; guest_read(ctx,F,rtvbb); CHECK(rtvbb!=0);
  // Null-desc SRV/RTV on texture: synthesized desc readback
  std::memset(ctx.mem+A,0,64);
  guest_write(ctx,A,(uint32_t)256); guest_write(ctx,A+4,(uint32_t)256);
  guest_write(ctx,A+8,(uint32_t)1); guest_write(ctx,A+12,(uint32_t)1);
  guest_write(ctx,A+16,(uint32_t)28); guest_write(ctx,A+20,(uint32_t)1);
  CHECK(com_call(device,5,A,0,F)==0);  // CreateTexture2D
  uint64_t tex=0; guest_read(ctx,F,tex); CHECK(tex!=0);
  CHECK(com_call(device,7,tex,0,F)==0);  // CreateSRV desc=null
  uint64_t srv=0; guest_read(ctx,F,srv); CHECK(srv!=0);
  std::memset(ctx.mem+G,0,40);
  CHECK(com_call(srv,8,G)==0);  // SRV GetDesc
  uint32_t sf=0,sd=0; guest_read(ctx,G,sf); guest_read(ctx,G+4,sd);
  CHECK(sf==28&&sd==4);  // R8G8B8A8_UNORM / TEXTURE2D, not 0/UNKNOWN
  uint64_t res2=0; CHECK(com_call(srv,7,F)==0); guest_read(ctx,F,res2);
  CHECK(res2==tex);  // SRV GetResource
  CHECK(com_call(device,9,tex,0,F)==0);  // CreateRTV desc=null
  uint64_t rtv2=0; guest_read(ctx,F,rtv2); CHECK(rtv2!=0);
  std::memset(ctx.mem+G,0,40); CHECK(com_call(rtv2,8,G)==0);
  guest_read(ctx,G,sf); guest_read(ctx,G+4,sd); CHECK(sf==28&&sd==4);
  // DeferredContext pp is r8 (flags,pp), not r9
  guest_write(ctx,F,(uint64_t)0);
  CHECK(com_call(device,27,0,F,0)==0);
  uint64_t defctx=0; guest_read(ctx,F,defctx); CHECK(defctx!=0);
  // Post-RTV_BB context setup: OM/viewport/IA/Flush/GetData/Finish
  guest_write(ctx,E,rtvbb);
  CHECK(com_call(context,33,1,E,0)==0);      // OMSetRenderTargets
  std::memset(ctx.mem+G,0,24);
  float vw=1280.0f,vh=720.0f;
  std::memcpy(ctx.mem+G+8,&vw,4); std::memcpy(ctx.mem+G+12,&vh,4);
  CHECK(com_call(context,44,1,G)==0);        // RSSetViewports
  CHECK(com_call(context,17,0)==0);          // IASetInputLayout(null ok)
  CHECK(com_call(context,111)==0);           // Flush
  std::memset(ctx.mem+G,0xff,16);
  CHECK(com_call(context,29,buffer,G,16)==0);  // GetData zero-fills
  CHECK(ctx.mem[G]==0 && ctx.mem[G+15]==0);
  CHECK(com_call(context,114,0,F)==0);       // FinishCommandList pp
  uint64_t cmdlist=0; guest_read(ctx,F,cmdlist); CHECK(cmdlist!=0);
  // Context state round-trips (draw batch): OM/IA/RS/VS/PS getters
  // must write stored state, not S_OK over uninitialized memory.
  guest_write(ctx,E,(uint64_t)0); guest_write(ctx,F,(uint64_t)0);
  CHECK(com_call(context,89,1,E,F)==0);      // OMGetRenderTargets
  uint64_t got=0; guest_read(ctx,E,got); CHECK(got==rtvbb);
  guest_write(ctx,G,(uint32_t)1);            // capacity in
  std::memset(ctx.mem+H,0,24);
  CHECK(com_call(context,95,G,H)==0);        // RSGetViewports
  uint32_t nvp=0; guest_read(ctx,G,nvp); CHECK(nvp==1);
  float gw=0; std::memcpy(&gw,ctx.mem+H+8,4); CHECK(gw==1280.0f);
  CHECK(com_call(context,11,rtvbb,0,0)==0);  // VSSetShader (any obj)
  guest_write(ctx,E,(uint64_t)0);
  CHECK(com_call(context,76,E,0,0)==0);      // VSGetShader
  guest_read(ctx,E,got); CHECK(got==rtvbb);
  guest_write(ctx,E,srv);
  CHECK(com_call(context,8,0,1,E)==0);       // PSSetShaderResources
  guest_write(ctx,F,(uint64_t)0);
  CHECK(com_call(context,73,0,1,F)==0);      // PSGetShaderResources
  guest_read(ctx,F,got); CHECK(got==srv);
  CHECK(com_call(context,17,rtvbb)==0);      // IASetInputLayout
  guest_write(ctx,E,(uint64_t)0);
  CHECK(com_call(context,78,E)==0);          // IAGetInputLayout
  guest_read(ctx,E,got); CHECK(got==rtvbb);
  CHECK(com_call(context,112)==0);           // GetType immediate
  // Draw variants all counted (instanced/indirect/dispatch too)
  CHECK(com_call(context,20,3,1,0,0)==0);    // DrawIndexedInstanced
  CHECK(com_call(context,41,1,1,1)==0);      // Dispatch
  CHECK(com_call(context,51,srv,G)==0);      // ClearUAVUint counted
  CHECK(com_call(context,110)==0);           // ClearState resets
  guest_write(ctx,E,(uint64_t)1);
  CHECK(com_call(context,89,1,E,F)==0);
  guest_read(ctx,E,got); CHECK(got==0);
  guest_write(ctx,G,(uint32_t)1);
  CHECK(com_call(context,95,G,H)==0);
  guest_read(ctx,G,nvp); CHECK(nvp==0);
  // QI IDXGIDevice -> wrapper -> GetAdapter (device fault path)
  const uint8_t dxdevd4[8]={0x8c,0x32,0x88,0xfd,0x5f,0x44,0xc8,0x4c};
  put_guid(A,0x54ec77fa,0x1377,0x44e6,dxdevd4);
  CHECK(com_call(device,0,A,F)==0);
  uint64_t dxdev=0; guest_read(ctx,F,dxdev); CHECK(dxdev!=0 && dxdev!=device);
  CHECK(com_call(dxdev,7,G)==0);             // GetAdapter
  uint64_t ad2=0; guest_read(ctx,G,ad2); CHECK(ad2!=0);
  put_guid(A,0x770aae78,0xf26f,0x4dba,f1d4);
  CHECK(com_call(dxdev,6,A,F)==0);           // GetParent -> factory
  uint64_t fac3=0; guest_read(ctx,F,fac3); CHECK(fac3!=0);
  // CreateVertexShader pp at stack0; InputLayout pp at stack1
  std::memset(ctx.mem+B,0xaa,64);
  CHECK(com_call(device,12,B,64,0,F)==0);
  uint64_t vs=0; guest_read(ctx,F,vs); CHECK(vs!=0);
  CHECK(com_call(device,12,0,0,0,F)==0x80070057u);  // null bytecode honest
  stack(1,F);
  CHECK(com_call(device,11,B,1,B,64)==0);
  uint64_t il=0; guest_read(ctx,F,il); CHECK(il!=0);
  // 11_1-only level list accepted; AndSwapChain outs all written
  guest_write(ctx,A,(uint32_t)0xb100);
  std::memset(ctx.mem+B,0,72); guest_write(ctx,B,(uint32_t)1920);
  guest_write(ctx,B+4,(uint32_t)1080);
  stack(0,A); stack(1,1); stack(2,7); stack(3,B); stack(4,E);
  stack(5,F); stack(6,G); stack(7,H);
  CHECK(call("d3d11.dll","D3D11CreateDeviceAndSwapChain",0,1,0,0x20)==0);
  uint64_t sc2=0,dev2b=0,ctx2=0; uint32_t lvl2=0;
  guest_read(ctx,E,sc2); guest_read(ctx,F,dev2b);
  guest_read(ctx,G,lvl2); guest_read(ctx,H,ctx2);
  CHECK(sc2!=0 && dev2b!=0 && ctx2!=0 && lvl2==0xb100);
  CHECK(com_call(sc2,9,0,A,F)==0);           // GetBuffer
  uint64_t bb=0; guest_read(ctx,F,bb); CHECK(bb!=0);
  CHECK(com_call(dev2b,40,F)==0);            // GetImmediateContext
  uint64_t ic=0; guest_read(ctx,F,ic); CHECK(ic==ctx2);
  // CreateDXGIFactory2 + D3DCreateBlob + D3DCompile honest E_NOTIMPL
  put_guid(A,0x50c83a1c,0xe072,0x4c48,(const uint8_t[]){0x87,0xb0,0x36,0x30,0xfa,0x36,0xa6,0xd0});
  CHECK(call("dxgi.dll","CreateDXGIFactory2",0,A,F)==0);
  uint64_t fac2=0; guest_read(ctx,F,fac2); CHECK(fac2!=0);
  CHECK(call("d3dcompiler_47.dll","D3DCreateBlob",128,F)==0);
  uint64_t blob=0; guest_read(ctx,F,blob); CHECK(blob!=0);
  CHECK(com_call(blob,4)==128);
  CHECK(com_call(blob,3)!=0);
  put8(B,"main"); put8(C,"vs_5_0");
  stack(1,B); stack(2,C); stack(5,E); stack(6,F);
  guest_write(ctx,E,(uint64_t)123); guest_write(ctx,F,(uint64_t)456);
  CHECK(call("d3dcompiler_47.dll","D3DCompile",B,4,0,0)==0x80004001u);
  uint64_t zc=1; guest_read(ctx,E,zc); CHECK(zc==0);
  // DXBC input to D3DCompile: stored verbatim, S_OK; error blob on HLSL
  uint64_t errb=0; guest_read(ctx,F,errb); CHECK(errb!=0);
  std::memcpy(ctx.mem+B,"DXBC",4); std::memset(ctx.mem+B+4,0x5a,60);
  stack(5,E); stack(6,F);
  CHECK(call("d3dcompiler_47.dll","D3DCompile",B,64,0,0)==0);
  uint64_t codeb=0; guest_read(ctx,E,codeb); CHECK(codeb!=0);
  CHECK(com_call(codeb,4)==64);
  // Whole QI interface family (device FatalAppExitW after
  // QI IDXGIDevice1 E_NOINTERFACE): every version answers, extra
  // slots dispatch, MaximumFrameLatency is a real store.
  {
    struct IidCase { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
    auto qi_ok = [&](uint64_t obj, const IidCase& iid) {
      put_guid(A, iid.d1, iid.d2, iid.d3, iid.d4);
      guest_write(ctx, F, (uint64_t)0);
      uint64_t hr = com_call(obj, 0, A, F);
      uint64_t out = 0; guest_read(ctx, F, out);
      return hr == 0 && out != 0;
    };
    // IDXGIDevice1-4 from device -> wrapper; latency store roundtrip
    CHECK(qi_ok(device, {0x77db970f,0x6276,0x48ba,{0xba,0x28,0x07,0x01,0x43,0xb4,0x39,0x2c}}));
    uint64_t dxdev1 = 0; guest_read(ctx, F, dxdev1);
    CHECK(dxdev1 != 0 && dxdev1 != device);
    CHECK(com_call(dxdev1, 13, E) == 0);  // GetMaximumFrameLatency
    uint32_t lat = 0; guest_read(ctx, E, lat); CHECK(lat == 1);
    CHECK(com_call(dxdev1, 12, 3) == 0);  // SetMaximumFrameLatency(3)
    CHECK(com_call(dxdev1, 13, E) == 0);
    guest_read(ctx, E, lat); CHECK(lat == 3);
    CHECK(com_call(dxdev1, 17) == 0);     // Trim (Device3)
    CHECK(qi_ok(device, {0x05008617,0xfbfd,0x4051,{0xa7,0x90,0x14,0x48,0x84,0xb4,0xf6,0xa9}}));
    CHECK(qi_ok(device, {0x6007896c,0x3244,0x4afd,{0xbf,0x18,0xa6,0xd3,0xbe,0xda,0x50,0x23}}));
    CHECK(qi_ok(device, {0x95b4f95f,0xd8da,0x4ca4,{0x9e,0xe6,0x3b,0x76,0xd5,0x96,0x8a,0x10}}));
    // QI back from DXGI wrapper to ID3D11Device5 -> underlying device
    CHECK(qi_ok(dxdev1, {0x8ffde202,0xa0e7,0x45df,{0x9e,0x01,0xe8,0x37,0x80,0x1b,0x5e,0xa0}}));
    uint64_t back_dev = 0; guest_read(ctx, F, back_dev);
    CHECK(back_dev == device);
    // ID3D11Device1-5 same object; GetImmediateContext1/2/3 real
    CHECK(qi_ok(device, {0xa04bfb29,0x08ef,0x43d6,{0xa4,0x9c,0xa9,0xbd,0xbd,0xcb,0xe6,0x86}}));
    CHECK(qi_ok(device, {0x9d06dffa,0xd1e5,0x4d07,{0x83,0xa8,0x1b,0xb1,0x23,0xf2,0xf8,0x41}}));
    CHECK(qi_ok(device, {0xa05c8c37,0xd2c6,0x4732,{0xb3,0xa0,0x9c,0xe0,0xb0,0xdc,0x9a,0xe6}}));
    CHECK(qi_ok(device, {0x8992ab71,0x02e6,0x4b8d,{0xba,0x48,0xb0,0x56,0xdc,0xda,0x42,0xc4}}));
    CHECK(com_call(device, 43, F) == 0);
    uint64_t ic1 = 0; guest_read(ctx, F, ic1); CHECK(ic1 == context);
    CHECK(com_call(device, 50, F) == 0);
    CHECK(com_call(device, 61, F) == 0);
    stack(0, F);
    CHECK(com_call(device, 68, 0, 0, A, F) == 0);  // CreateFence pp stack0
    uint64_t fence = 0; guest_read(ctx, F, fence); CHECK(fence != 0);
    // Device1-5 creation slots (were E_NOTIMPL between swapchain
    // and first present): BlendState1 pp=r8, Texture2D1/RTV1 pp=r9
    CHECK(com_call(device, 45, A, F) == 0);
    uint64_t bs1 = 0; guest_read(ctx, F, bs1); CHECK(bs1 != 0);
    CHECK(com_call(device, 54, A, 0, F) == 0);
    uint64_t tex1 = 0; guest_read(ctx, F, tex1); CHECK(tex1 != 0);
    CHECK(com_call(device, 59, tex1, 0, F) == 0);
    uint64_t rtv1 = 0; guest_read(ctx, F, rtv1); CHECK(rtv1 != 0);
    CHECK(com_call(device, 9, tex1, 0, F) == 0);   // CreateRenderTargetView
    uint64_t rtv = 0; guest_read(ctx, F, rtv); CHECK(rtv != 0);
    CHECK(com_call(device, 9, tex1, 0, 0x7ffffffff000ull) == 0x80070057u);  // bad pp honest
    // ID3D11DeviceContext1-4
    CHECK(qi_ok(context, {0xbbb2c6fa,0xb5fb,0x4082,{0x8e,0x6b,0x38,0x8b,0x8c,0xfa,0x90,0xe1}}));
    CHECK(qi_ok(context, {0x420d5b32,0xb90c,0x4da4,{0xbe,0xf0,0x35,0x9f,0x6a,0x24,0xa8,0x3a}}));
    CHECK(qi_ok(context, {0xb4e3c01d,0xe79e,0x4637,{0x91,0xb2,0x51,0x0e,0x9f,0x4c,0x9b,0x8f}}));
    CHECK(qi_ok(context, {0x917600da,0xf58c,0x4c33,{0x98,0xd8,0x3e,0x15,0xb3,0x90,0xfa,0x24}}));
    // ID3D11Multithread wrapper: protected store shared via device
    CHECK(qi_ok(device, {0x9b7e4e00,0x342c,0x4106,{0xa1,0x9f,0x4f,0x27,0x04,0xf6,0x89,0xf0}}));
    uint64_t mt = 0; guest_read(ctx, F, mt); CHECK(mt != 0 && mt != device);
    CHECK(com_call(mt, 5, 1) == 0);       // SetMultithreadProtected(TRUE)
    CHECK(com_call(mt, 6) == 1);          // GetMultithreadProtected
    CHECK(com_call(mt, 3) == 0 && com_call(mt, 4) == 0);  // Enter/Leave
    CHECK(qi_ok(context, {0x9b7e4e00,0x342c,0x4106,{0xa1,0x9f,0x4f,0x27,0x04,0xf6,0x89,0xf0}}));
    uint64_t mt2 = 0; guest_read(ctx, F, mt2);
    CHECK(com_call(mt2, 6) == 1);         // same device store
    // IDXGISwapChain1-4 + latency/index slots
    CHECK(qi_ok(swap, {0x790a45f7,0x0d42,0x4876,{0x98,0x3a,0x0a,0x55,0xcf,0xe6,0xf4,0xaa}}));
    CHECK(qi_ok(swap, {0xa8be2ac4,0x199f,0x4946,{0xb3,0x31,0x79,0x59,0x9f,0xb9,0x8d,0xe7}}));
    CHECK(qi_ok(swap, {0x94d99bdb,0xf1f8,0x4ab0,{0xb2,0x36,0x7d,0xa0,0x17,0x0e,0xda,0xb1}}));
    CHECK(qi_ok(swap, {0x3d585d5a,0xbd4a,0x489e,{0xb1,0xf4,0x3d,0xbc,0xb6,0x45,0x2f,0xfb}}));
    CHECK(com_call(swap, 31, 2) == 0);    // SetMaximumFrameLatency
    CHECK(com_call(swap, 32, E) == 0);
    guest_read(ctx, E, lat); CHECK(lat == 2);
    CHECK(com_call(swap, 36) == 0);       // GetCurrentBackBufferIndex
    // Loading-stall batch (device 2026-12-28 presents=20 shader=70
    // draw=0, 3 INFINITE waiters, reads frozen): every event-signal
    // contract that returned S_OK without signaling now signals.
    {
      // EnqueueSetEvent signals synchronously (work is synchronous)
      uint64_t ev = call(K, "CreateEventW", 0, 0, 0, 0);
      CHECK(ev != 0);
      CHECK(call(K, "WaitForSingleObject", ev, 0) == 0x102);
      CHECK(com_call(dxdev1, 16, ev) == 0);  // EnqueueSetEvent
      CHECK(call(K, "WaitForSingleObject", ev, 0) == 0);
      // Frame-latency waitable: real event, initially signaled,
      // re-signaled by Present after the wait consumes it
      uint64_t fl = com_call(swap, 33);
      CHECK(fl != 0);
      CHECK(com_call(swap, 33) == fl);       // same object each call
      // Semaphore-like: latency=2 holds 2 tokens initially
      // (pipeline-fill waits before first Present), Present
      // releases one more.
      CHECK(call(K, "WaitForSingleObject", fl, 0) == 0);
      CHECK(call(K, "WaitForSingleObject", fl, 0) == 0);
      CHECK(call(K, "WaitForSingleObject", fl, 0) == 0x102);
      CHECK(com_call(swap, 8, 0, 0) == 0);   // Present
      CHECK(call(K, "WaitForSingleObject", fl, 0) == 0);
      // Fence: SetEventOnCompletion pending until Signal reaches it
      uint64_t fev = call(K, "CreateEventW", 0, 0, 0, 0);
      CHECK(com_call(fence, 8) == 0);        // GetCompletedValue
      CHECK(com_call(fence, 9, 5, fev) == 0);
      CHECK(call(K, "WaitForSingleObject", fev, 0) == 0x102);
      CHECK(com_call(fence, 10, 5) == 0);    // Signal(5)
      CHECK(com_call(fence, 8) == 5);
      CHECK(call(K, "WaitForSingleObject", fev, 0) == 0);
      CHECK(com_call(fence, 9, 3, fev) == 0);  // already complete
      CHECK(call(K, "WaitForSingleObject", fev, 0) == 0);
      // MsgWait wakes on a signaled handle, not only messages
      uint64_t mev = call(K, "CreateEventW", 0, 0, 1, 0);
      guest_write(ctx, H, mev);
      stack(0, 0x4ff);                      // mask; timeout in R9
      CHECK(call("user32.dll", "MsgWaitForMultipleObjects",
                 1, H, 0, 1000) == 0);
      uint64_t mev2 = call(K, "CreateEventW", 0, 0, 0, 0);
      guest_write(ctx, H, mev2);
      stack(0, 0x4ff);
      CHECK(call("user32.dll", "MsgWaitForMultipleObjects",
                 1, H, 0, 30) == 258);       // WAIT_TIMEOUT
      guest_write(ctx, H, (uint64_t)0xdead);
      stack(0, 0x4ff);
      CHECK(call("user32.dll", "MsgWaitForMultipleObjects",
                 1, H, 0, 30) == 0xffffffffull); // WAIT_FAILED
    }
    // IDXGIFactory1-7 + EnumAdapterByGpuPreference / CheckFeatureSupport
    CHECK(qi_ok(factory, {0x25483823,0xcd46,0x4c7d,{0x86,0xca,0x47,0xaa,0x95,0xb8,0x37,0xbd}}));
    CHECK(qi_ok(factory, {0x1bc6ea02,0xef36,0x464f,{0xbf,0x0c,0x21,0xca,0x39,0xe5,0x16,0x8a}}));
    CHECK(qi_ok(factory, {0x7632e1f5,0xee65,0x4dca,{0x87,0xfd,0x84,0xcd,0x75,0xf8,0x83,0x8d}}));
    CHECK(qi_ok(factory, {0xc1b6694f,0xff09,0x44a9,{0xb0,0x3c,0x77,0x90,0x0a,0x0a,0x1d,0x17}}));
    CHECK(qi_ok(factory, {0xa4966eed,0x76db,0x44da,{0x84,0xc1,0xee,0x9a,0x7a,0xfb,0x20,0xa8}}));
    CHECK(com_call(factory, 25) == 0);    // GetCreationFlags
    CHECK(com_call(factory, 29, 0, 1, A, F) == 0);  // EnumAdapterByGpuPreference
    uint64_t ad3 = 0; guest_read(ctx, F, ad3); CHECK(ad3 != 0);
    std::memset(ctx.mem + E, 0xff, 4);
    CHECK(com_call(factory, 28, 0, E, 4) == 0);  // tearing FALSE
    uint32_t tear = 1; guest_read(ctx, E, tear); CHECK(tear == 1);  // ALLOW_TEARING
    // IDXGIAdapter1-4 + QueryVideoMemoryInfo/GetDesc3
    CHECK(qi_ok(adapter, {0x29038f61,0x3839,0x4626,{0x91,0xfd,0x08,0x68,0x79,0x01,0x1a,0x05}}));
    CHECK(qi_ok(adapter, {0x0aa1ae0a,0xfa0e,0x4b84,{0x86,0x44,0xe0,0x5f,0xf8,0xe5,0xac,0xb5}}));
    CHECK(qi_ok(adapter, {0x645967a4,0x1392,0x4310,{0xa7,0x98,0x80,0x53,0xce,0x3e,0x93,0xfd}}));
    CHECK(qi_ok(adapter, {0x3c8d99d1,0x4fbf,0x4181,{0xa8,0x2c,0xaf,0x66,0xbf,0x7b,0xd2,0x4e}}));
    CHECK(com_call(adapter, 14, 0, E) == 0);  // QueryVideoMemoryInfo
    uint64_t budget = 0; guest_read(ctx, E, budget); CHECK(budget != 0);
    CHECK(com_call(adapter, 18, G) == 0);        // GetDesc3
    // DXGIGetDebugInterface1 real debug object (was E_NOTIMPL)
    put_guid(A, 0xc5a05f0c, 0x16f2, 0x4adf,
             (const uint8_t[]){0x9f,0x4d,0xa8,0xc4,0xd5,0x8a,0xc5,0x50});
    CHECK(call("dxgi.dll", "DXGIGetDebugInterface1", 0, A, F) == 0);
    uint64_t dbg = 0; guest_read(ctx, F, dbg); CHECK(dbg != 0);
    CHECK(com_call(dbg, 3, 0, 0) == 0);   // ReportLiveObjects
    CHECK(qi_ok(device, {0x79cf2233,0x7536,0x4948,{0x9d,0x36,0x1e,0x46,0x92,0xdc,0x57,0x60}}));
    // GetParent topology (device FatalAppExitW: GetParent 80004002
    // after SetMaximumFrameLatency): every DXGI object answers its
    // real parent and logs the IID, even an unlisted factory IID.
    auto get_parent_ok = [&](uint64_t obj, const IidCase& iid) {
      put_guid(A, iid.d1, iid.d2, iid.d3, iid.d4);
      guest_write(ctx, F, (uint64_t)0);
      uint64_t hr = com_call(obj, 6, A, F);
      uint64_t out = 0; guest_read(ctx, F, out);
      return hr == 0 && out != 0;
    };
    // dxdev1 -> factory for Factory/Factory1/Factory2/Unknown/unlisted
    CHECK(get_parent_ok(dxdev1, {0x7b7166ec,0x21c7,0x44ae,{0xb2,0x1a,0xc9,0xae,0x32,0x1a,0xe3,0x69}}));
    CHECK(get_parent_ok(dxdev1, {0x770aae78,0xf26f,0x4dba,{0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87}}));
    CHECK(get_parent_ok(dxdev1, {0x50c83a1c,0xe072,0x4c48,{0x87,0xb0,0x36,0x30,0xfa,0x36,0xa6,0xd0}}));
    CHECK(get_parent_ok(dxdev1, {0,0,0,{0xc0,0,0,0,0,0,0,0x46}}));
    CHECK(get_parent_ok(dxdev1, {0x68685066,0xfc4d,0x4c6d,{0x92,0x50,0xd6,0x36,0x0b,0xbd,0x9c,0x2c}}));
    uint64_t fac4 = 0; guest_read(ctx, F, fac4);
    CHECK(com_call(fac4, 13) == 1);  // parent really is a factory (IsCurrent)
    // Adapter-desc fault: guest asked GetParent for the ADAPTER but
    // got a factory object; adapter GetDesc landed in factory
    // MakeWindowAssociation, EnumOutputs in EnumAdapters, output
    // GetDisplayModeList(format=0x1c) in adapter GetDesc -> host
    // fault writing desc at 0x1c. Parent kind must match the IID.
    CHECK(get_parent_ok(dxdev1, {0x2411e7e1,0x12ac,0x4ccf,{0xbd,0x14,0x97,0x98,0xe8,0x53,0x4d,0xc0}}));
    uint64_t padapter = 0; guest_read(ctx, F, padapter);
    CHECK(padapter != 0);
    std::memset(ctx.mem + G, 0, 312);
    CHECK(com_call(padapter, 8, G) == 0);   // adapter GetDesc, not MakeWindowAssociation
    uint32_t vendor = 0; guest_read(ctx, G + 256, vendor);
    CHECK(vendor == 0x5143);
    CHECK(com_call(padapter, 7, 0, F) == 0);  // EnumOutputs -> output
    uint64_t poutput = 0; guest_read(ctx, F, poutput);
    CHECK(poutput != 0);
    guest_write(ctx, E, (uint32_t)1);
    // GetDisplayModeList(format=28, flags=0, pNumModes, pDesc)
    CHECK(com_call(poutput, 8, 28, 0, E, G) == 0);
    uint32_t mw = 0; guest_read(ctx, G, mw); CHECK(mw == 640);
    uint32_t nmodes = 0; guest_read(ctx, E, nmodes); CHECK(nmodes == 28);
    // Full fill contains 1920x1080 (mode index 16).
    // DXGI_MODE_DESC stride is 28, not 32 (DESC1): 32-stride fill
    // overran the guest's 28*want buffer (device timeout/spin
    // 2026-12-27). Canary past 28*28 must survive.
    guest_write(ctx, E, (uint32_t)28);
    guest_write(ctx, G + 28 * 28, (uint32_t)0xC0FFEE11);
    CHECK(com_call(poutput, 8, 28, 0, E, G) == 0);
    guest_read(ctx, G + 16 * 28, mw); CHECK(mw == 1920);
    uint32_t canary = 0; guest_read(ctx, G + 28 * 28, canary);
    CHECK(canary == 0xC0FFEE11);
    // Unlisted parent IID: honest E_NOINTERFACE, pp zeroed, logged.
    put_guid(A, 0xdeadbeef, 0x1234, 0x5678,
             (const uint8_t[]){1,2,3,4,5,6,7,8});
    guest_write(ctx, F, (uint64_t)123);
    CHECK(com_call(dxdev1, 6, A, F) == 0x80004002u);
    uint64_t ppz = 1; guest_read(ctx, F, ppz); CHECK(ppz == 0);
    // adapter -> factory, swapchain -> factory, factory -> none
    CHECK(get_parent_ok(adapter, {0x770aae78,0xf26f,0x4dba,{0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87}}));
    CHECK(get_parent_ok(swap, {0x770aae78,0xf26f,0x4dba,{0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87}}));
    put_guid(A, 0x770aae78, 0xf26f, 0x4dba,
             (const uint8_t[]){0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87});
    CHECK(com_call(factory, 6, A, F) == 0x80004002u);
    // EnumOutputs[0] -> output object: GetDesc, QI Output1, parent=adapter
    CHECK(com_call(adapter, 7, 0, F) == 0);
    uint64_t output = 0; guest_read(ctx, F, output); CHECK(output != 0);
    std::memset(ctx.mem + G, 0, 96);
    CHECK(com_call(output, 7, G) == 0);  // GetDesc
    uint32_t right = 0, attached = 0;
    guest_read(ctx, G + 72, right); guest_read(ctx, G + 80, attached);
    CHECK(right == 1280 && attached == 1);
    CHECK(qi_ok(output, {0x00cddea8,0x939b,0x4b83,{0xa3,0x40,0xa6,0x85,0x22,0x66,0x66,0xcc}}));
    CHECK(get_parent_ok(output, {0x29038f61,0x3839,0x4626,{0x91,0xfd,0x08,0x68,0x79,0x01,0x1a,0x05}}));
    uint64_t ad4 = 0; guest_read(ctx, F, ad4);
    CHECK(com_call(ad4, 8, G) == 0);  // parent really is an adapter (GetDesc)
    CHECK(com_call(adapter, 7, 1, F) == 0x887a0002u);  // only one output
    // CreateSwapChainForHwnd: pp is arg6 (stack1), DESC1 normalized
    std::memset(ctx.mem + B, 0, 72);
    guest_write(ctx, B, (uint32_t)1600); guest_write(ctx, B + 4, (uint32_t)900);
    guest_write(ctx, B + 8, (uint32_t)28); guest_write(ctx, B + 24, (uint32_t)2);
    stack(0, 0); stack(1, F);
    CHECK(com_call(factory, 15, device, 0x70000000, B) == 0);
    uint64_t sc3 = 0; guest_read(ctx, F, sc3); CHECK(sc3 != 0);
    std::memset(ctx.mem + G, 0, 72);
    CHECK(com_call(sc3, 18, G) == 0);  // GetDesc1
    uint32_t sw3 = 0, sfmt = 0;
    guest_read(ctx, G, sw3); guest_read(ctx, G + 8, sfmt);
    CHECK(sw3 == 1600 && sfmt == 28);
    CHECK(com_call(sc3, 20, E) == 0);  // GetHwnd
    uint64_t hw3 = 0; guest_read(ctx, E, hw3); CHECK(hw3 == 0x70000000);
    // SwapChain GetDevice accepts Device1 IID too
    put_guid(A, 0xa04bfb29, 0x08ef, 0x43d6,
             (const uint8_t[]){0xa4,0x9c,0xa9,0xbd,0xbd,0xcb,0xe6,0x86});
    CHECK(com_call(sc3, 7, A, F) == 0);
    uint64_t dev4 = 0; guest_read(ctx, F, dev4); CHECK(dev4 == device);
  }
  // QueryInterface bad IID -> E_NOINTERFACE, AddRef/Release counts
  std::memset(ctx.mem+A,0,16); guest_write(ctx,A,(uint32_t)0xdeadbeef);
  CHECK(com_call(device,0,A,F)==0x80004002u);
  uint64_t refs=com_call(device,1);
  CHECK(com_call(device,2)==refs-1);
  // Identity mode (device): tagged heap pointers 0xb400... exceed
  // mem_size=2^48; guest_range must accept them or COM vtable writes
  // silently fail and the guest calls through a null vtable.
  {
    GuestCtx ic; ic.identity_mem = true; ic.mem = nullptr;
    ic.mem_size = (size_t)(1ULL << 48);
    CHECK(guest_range(ic, 0xb4000077f2c8ac90ull, 512));
    CHECK(!guest_range(ic, 0, 8));
    CHECK(!guest_range(ic, 0x1c, 304));  // misrouted format enum as desc ptr
    CHECK(!guest_range(ic, 0xffff, 8));
    // Untagging: guest sign-bit tagged-pointer idiom (mask
    // 0x7fffffffffffffff, fault dispatch 11949796) requires
    // guest-visible host ptrs with top byte zero / sign clear.
    CHECK(guest_untag(0xb4000077f2c8ac90ull) == 0x0077f2c8ac90ull);
    CHECK((guest_untag(0xb4000077f2c8ac90ull) & 0x7fffffffffffffffull) ==
          guest_untag(0xb4000077f2c8ac90ull));
    ShimFn imalloc = find_shim("api-ms-win-crt-heap-l1-1-0.dll", "malloc");
    CHECK(imalloc != nullptr);
    ic.gpr[RCX] = 64; imalloc(ic);
    CHECK(ic.gpr[RAX] != 0 && (ic.gpr[RAX] >> 56) == 0 &&
          (int64_t)ic.gpr[RAX] > 0);  // untagged, sign clear
    // Real identity D3D11CreateDevice: stack/outs on host heap.
    static uint64_t istack[32]; static uint64_t iout[4];
    static uint32_t ilevel = 0xb000;
    ic.gpr[RSP] = (uint64_t)(uintptr_t)istack;
    istack[5] = (uint64_t)(uintptr_t)&ilevel;   // levels (rsp+0x28)
    istack[6] = 1; istack[7] = 7;               // num, sdk
    istack[8] = (uint64_t)(uintptr_t)&iout[0];  // ppDevice
    istack[9] = (uint64_t)(uintptr_t)&iout[1];  // pLevel
    istack[10] = (uint64_t)(uintptr_t)&iout[2]; // ppContext
    ic.gpr[RCX] = 0; ic.gpr[RDX] = 1; ic.gpr[8] = 0; ic.gpr[9] = 0;
    ShimFn fn = find_shim("d3d11.dll", "D3D11CreateDevice");
    CHECK(fn != nullptr); fn(ic);
    CHECK(ic.gpr[RAX] == 0 && iout[0] != 0 && iout[2] != 0);
    uint64_t vt = 0, slot0 = 0;
    guest_read(ic, iout[0], vt);
    CHECK(vt != 0);
    guest_read(ic, vt, slot0);
    CHECK(slot0 == 0x7FF100000000ull);  // QI thunk VA guest will call
    // QI IDXGIDevice through the registered guest fn, identity ctx.
    static uint8_t iid[16] = {0xfa,0x77,0xec,0x54,0x77,0x13,0xe6,0x44,
                              0x8c,0x32,0x88,0xfd,0x5f,0x44,0xc8,0x4c};
    GuestFn qi = find_guest_fn(slot0);
    CHECK(qi != nullptr);
    ic.gpr[RCX] = iout[0];
    ic.gpr[RDX] = (uint64_t)(uintptr_t)iid;
    ic.gpr[8] = (uint64_t)(uintptr_t)&iout[3];
    qi(ic);
    CHECK(ic.gpr[RAX] == 0 && iout[3] != 0 && iout[3] != iout[0]);
    uint64_t wvt = 0; guest_read(ic, iout[3], wvt); CHECK(wvt != 0);
    // Identity GetParent(IDXGIAdapter) -> adapter kind; GetDesc at
    // 0x1c (device fault) must E_INVALIDARG, not fault the host.
    static uint8_t adiid[16] = {0xe1,0xe7,0x11,0x24,0xac,0x12,0xcf,0x4c,
                                0xbd,0x14,0x97,0x98,0xe8,0x53,0x4d,0xc0};
    static uint64_t iadapter = 0;
    GuestFn gp = find_guest_fn(0x7FF100000060ull);  // slot 6 thunk
    CHECK(gp != nullptr);
    ic.gpr[RCX] = iout[3];
    ic.gpr[RDX] = (uint64_t)(uintptr_t)adiid;
    ic.gpr[8] = (uint64_t)(uintptr_t)&iadapter;
    gp(ic);
    CHECK(ic.gpr[RAX] == 0 && iadapter != 0);
    GuestFn gd = find_guest_fn(0x7FF100000080ull);  // slot 8 thunk
    CHECK(gd != nullptr);
    ic.gpr[RCX] = iadapter; ic.gpr[RDX] = 0x1c; ic.gpr[8] = 0;
    gd(ic);
    CHECK(ic.gpr[RAX] == 0x80070057u);  // bad desc guarded, no host fault
    static uint8_t idesc[312];
    ic.gpr[RDX] = (uint64_t)(uintptr_t)idesc;
    gd(ic);
    CHECK(ic.gpr[RAX] == 0);
    uint32_t ivendor = 0;
    std::memcpy(&ivendor, idesc + 256, 4);
    CHECK(ivendor == 0x5143);
  }
  {  // open trace ring records + dumps without faulting
    dmc5rt::open_trace("CreateFileW", "sound\\init.bnk", 0x30010, 1234);
    dmc5rt::open_trace("fopen", "missing.wem", 0, 0);
    recomp_dump_opens();
    CHECK(true);
  }
  {  // RtlLookupFunctionEntry/RtlVirtualUnwind over a fake .pdata
    // (presents=1 stall: null entry spun the guest stack walk).
    const uint64_t base = 0x10000;
    ctx.image_base = base;
    guest_write(ctx, base + 0x3C, (uint32_t)0x80);       // e_lfanew
    guest_write(ctx, base + 0x80, (uint32_t)0x4550);     // PE\0\0
    uint64_t dir = base + 0x80 + 24 + 112 + 3 * 8;       // exception dir
    guest_write(ctx, dir, (uint32_t)0x2000);             // table RVA
    guest_write(ctx, dir + 4, (uint32_t)24);             // 2 entries
    // entry0: fn 0x1000-0x1100 unwind@0x2100; entry1: 0x1100-0x1200
    guest_write(ctx, base + 0x2000, (uint32_t)0x1000);
    guest_write(ctx, base + 0x2004, (uint32_t)0x1100);
    guest_write(ctx, base + 0x2008, (uint32_t)0x2100);
    guest_write(ctx, base + 0x200C, (uint32_t)0x1100);
    guest_write(ctx, base + 0x2010, (uint32_t)0x1200);
    guest_write(ctx, base + 0x2014, (uint32_t)0x2100);
    // UNWIND_INFO: v1|EHANDLER, prolog 4, 2 codes, no frame reg.
    // codes: ALLOC_SMALL 0x20 (info3), PUSH_NONVOL rbx (info3)
    uint64_t ui = base + 0x2100;
    guest_write(ctx, ui, (uint8_t)(1 | (1 << 3)));
    guest_write(ctx, ui + 1, (uint8_t)4);
    guest_write(ctx, ui + 2, (uint8_t)2);
    guest_write(ctx, ui + 3, (uint8_t)0);
    guest_write(ctx, ui + 4, (uint8_t)4);                // code offset
    guest_write(ctx, ui + 5, (uint8_t)((3 << 4) | 2));   // ALLOC_SMALL
    guest_write(ctx, ui + 6, (uint8_t)2);
    guest_write(ctx, ui + 7, (uint8_t)((3 << 4) | 0));   // PUSH rbx
    guest_write(ctx, ui + 8, (uint32_t)0x1300);          // handler RVA
    uint64_t entry = call(K, "RtlLookupFunctionEntry", base + 0x1050, E, 0);
    CHECK(entry == base + 0x2000);
    uint64_t img = 0; guest_read(ctx, E, img); CHECK(img == base);
    CHECK(call(K, "RtlLookupFunctionEntry", base + 0x1150, E, 0) ==
          base + 0x200C);
    CHECK(call(K, "RtlLookupFunctionEntry", base + 0x9000, E, 0) == 0);
    // Context: rsp -> [saved rbx][ret]; alloc 0x20 above that.
    const uint64_t cctx = 0x30000, stk = 0x31000;
    guest_write(ctx, stk + 0x20, (uint64_t)0xB0B);
    guest_write(ctx, stk + 0x28, (uint64_t)(base + 0x5000));
    guest_write(ctx, cctx + 0x98, stk);                  // Rsp
    stack(0, cctx); stack(1, E); stack(2, F);
    uint64_t handler = call(K, "RtlVirtualUnwind", 1, base,
                            base + 0x1050, entry);
    CHECK(handler == base + 0x1300);
    uint64_t rip = 0, rsp = 0, rbx = 0, hd = 0;
    guest_read(ctx, cctx + 0xF8, rip);
    guest_read(ctx, cctx + 0x98, rsp);
    guest_read(ctx, cctx + 0x90, rbx);
    guest_read(ctx, E, hd);
    CHECK(rip == base + 0x5000 && rsp == stk + 0x30 && rbx == 0xB0B);
    CHECK(hd == ui + 12);
    ctx.image_base = 0x140000000ull;
  }
  {
    // Producer batch 2026-12-28: DuplicateHandle pseudo-thread,
    // named Local\\ identity, condvar re-init waiter accounting.
    stack(0,0); stack(1,0); stack(2,0);
    CHECK(call(K,"DuplicateHandle",~0ull,~1ull,~0ull,F)==1);
    uint64_t th=0; guest_read(ctx,F,th); CHECK(th!=0);
    CHECK(call(K,"GetExitCodeThread",th,G)==1);
    uint32_t ec=0; guest_read(ctx,G,ec); CHECK(ec==259);
    CHECK(call(K,"GetExitCodeThread",~1ull,G)==1);
    // Named event: Local\\x == x, close original, dup keeps identity.
    auto put_w=[&](uint64_t at,const char* v){
      for(size_t i=0;;i++){ guest_write(ctx,at+i*2,(uint16_t)(uint8_t)v[i]);
        if(!v[i]) break; } };
    put_w(A,"Local\\dmc5testev");
    uint64_t nev=call(K,"CreateEventW",0,1,0,A); CHECK(nev!=0);
    put_w(B,"dmc5testev");
    uint64_t nev2=call(K,"CreateEventW",0,1,0,B);
    CHECK(nev2==nev);  // same object, ERROR_ALREADY_EXISTS path
    stack(0,0); stack(1,0); stack(2,0);
    CHECK(call(K,"DuplicateHandle",~0ull,nev,~0ull,F)==1);
    uint64_t ndup=0; guest_read(ctx,F,ndup); CHECK(ndup!=0);
    CHECK(call(K,"CloseHandle",nev)==1);
    uint64_t nev3=call(K,"CreateEventW",0,1,0,B);
    CHECK(nev3==ndup);  // identity survived original close
    CHECK(call(K,"SetEvent",ndup)==1);
    CHECK(call(K,"WaitForSingleObject",nev3,0)==0);
  }
  std::printf("[shim-batch3] %d checks, %d fails\n", checks, fails);
  return fails ? 1 : 0;
}
