// Phase F batch 2: USER32 remaining + MSVCP140 iostream semantics.
#include "dmc5rt/guest.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/window.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
using namespace dmc5rt;
extern "C" uint64_t recomp_data_import(const char*, const char*);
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
static void put16(uint64_t at, const char* s) {
  for (size_t i=0;;i++){ guest_write(ctx, at+i*2, (uint16_t)s[i]); if(!s[i]) break; }
}
enum : uint64_t { A=0x2000,B=0x2400,C=0x2800,D=0x2C00,E=0x3000,F=0x3400 };
int main() {
  if (!guest_init(ctx, 4<<20)) return 1;
  ctx.image_base = 0x140000000ull; ctx.gpr[RSP] = 0x8000;
  register_win32_shims(); reset_virtual_windows_for_test();
  const char* U = "user32.dll"; const char* M = "msvcp140.dll";
  // Register class + create window at (100,50) 800x600 via existing shims.
  std::memset(ctx.mem+A,0,128); guest_write(ctx,A,(uint32_t)80);
  put16(B,"Cls"); guest_write(ctx,A+64,B);
  CHECK(call(U,"RegisterClassExW",A)!=0);
  put16(C,"Cls"); put16(D,"Title");
  guest_write(ctx,0x8000+0x28,(uint64_t)100); guest_write(ctx,0x8000+0x30,(uint64_t)50);
  guest_write(ctx,0x8000+0x38,(uint64_t)800); guest_write(ctx,0x8000+0x40,(uint64_t)600);
  guest_write(ctx,0x8000+0x48,(uint64_t)0); guest_write(ctx,0x8000+0x50,(uint64_t)0);
  guest_write(ctx,0x8000+0x58,(uint64_t)0);
  uint64_t hwnd = call(U,"CreateWindowExW",0,C,D,0x10cf0000);
  CHECK(hwnd!=0);
  // Coordinates round-trip.
  guest_write(ctx,E,(int32_t)150); guest_write(ctx,E+4,(int32_t)80);
  CHECK(call(U,"ScreenToClient",hwnd,E)==1);
  int32_t x=0,y=0; guest_read(ctx,E,x); guest_read(ctx,E+4,y);
  CHECK(x==42 && y==-10);  // client origin = frame8 + caption32
  CHECK(call(U,"ClientToScreen",hwnd,E)==1);
  guest_read(ctx,E,x); guest_read(ctx,E+4,y); CHECK(x==150 && y==80);
  CHECK(call(U,"ScreenToClient",0xdead,E)==0);
  // Cursor + clip + show count.
  CHECK(call(U,"SetCursorPos",10,20)==1);
  CHECK(call(U,"GetCursorPos",E)==1);
  guest_read(ctx,E,x); guest_read(ctx,E+4,y); CHECK(x==10&&y==20);
  guest_write(ctx,E,(int32_t)0); guest_write(ctx,E+4,(int32_t)0);
  guest_write(ctx,E+8,(int32_t)5); guest_write(ctx,E+12,(int32_t)5);
  CHECK(call(U,"ClipCursor",E)==1);
  call(U,"SetCursorPos",100,100); call(U,"GetCursorPos",F);
  guest_read(ctx,F,x); guest_read(ctx,F+4,y); CHECK(x==4&&y==4);
  CHECK(call(U,"ClipCursor",0)==1);
  CHECK((int64_t)call(U,"ShowCursor",1)==1);
  CHECK((int64_t)call(U,"ShowCursor",0)==0);
  // Props, active/foreground/capture, parent/desktop/enabled/iconic.
  put16(B,"MyProp"); CHECK(call(U,"SetPropW",hwnd,B,0x1234)==1);
  CHECK(call(U,"GetPropW",hwnd,B)==0x1234);
  put16(B,"Nope"); CHECK(call(U,"GetPropW",hwnd,B)==0);
  CHECK(call(U,"GetDesktopWindow")!=0);
  CHECK(call(U,"SetActiveWindow",hwnd)==hwnd);  // prev active: create-visible already activated it (gate batch)
  CHECK(call(U,"GetActiveWindow")==hwnd);
  CHECK(call(U,"GetForegroundWindow")==hwnd);
  CHECK(call(U,"GetParent",hwnd)==0);
  CHECK(call(U,"IsWindowEnabled",hwnd)==1);
  CHECK(call(U,"IsIconic",hwnd)==0);
  CHECK(call(U,"SetCapture",hwnd)==0);
  CHECK(call(U,"ReleaseCapture")==1);
  CHECK(call(U,"GetLastActivePopup",hwnd)==hwnd);
  // Rect helpers + display + workarea.
  guest_write(ctx,0x8000+0x28,(uint64_t)40);
  CHECK(call(U,"SetRect",E,1,2,3)==1);
  int32_t r[4]; for(int i=0;i<4;i++) guest_read(ctx,E+i*4,r[i]);
  CHECK(r[0]==1&&r[1]==2&&r[2]==3&&r[3]==40);
  CHECK(call(U,"AdjustWindowRect",E,0x00cf0000,0)==1);
  for(int i=0;i<4;i++) guest_read(ctx,E+i*4,r[i]);
  CHECK(r[0]==-7&&r[2]==11&&r[3]==48);  // thick frame 8, caption 32 top
  // One virtual display everywhere: workarea/enum/monitor/DXGI all
  // 1920x1080@120 (was 2620x1215 panel vs DXGI 1920x1080).
  CHECK(call(U,"SystemParametersInfoW",0x30,0,E,0)==1);
  for(int i=0;i<4;i++) guest_read(ctx,E+i*4,r[i]);
  CHECK(r[2]==1920&&r[3]==1080);
  std::memset(ctx.mem+E,0,256); guest_write(ctx,E+68,(uint16_t)220);
  CHECK(call(U,"EnumDisplaySettingsW",0,0xffffffff,E)==1);
  uint32_t w=0,h=0,f=0; guest_read(ctx,E+172,w); guest_read(ctx,E+176,h);
  guest_read(ctx,E+184,f); CHECK(w==1920&&h==1080&&f==120);
  uint32_t fields=0,bits=0; guest_read(ctx,E+72,fields);
  guest_read(ctx,E+168,bits); CHECK(fields==0x004C0000u && bits==32);
  // Full mode list matches DXGI: 28 modes, 1920x1080 present.
  bool saw1080=false; int modes=0;
  for (int m=0;m<64;m++) {
    std::memset(ctx.mem+E,0,256); guest_write(ctx,E+68,(uint16_t)220);
    if (!call(U,"EnumDisplaySettingsW",0,(uint64_t)m,E)) break;
    modes++; guest_read(ctx,E+172,w); guest_read(ctx,E+176,h);
    if (w==1920&&h==1080) saw1080=true;
  }
  CHECK(modes==28 && saw1080);
  CHECK(call(U,"EnumDisplaySettingsExW",0,0xffffffff,E,0)==1);
  // Client rect excludes frame/caption: 800x600 captioned thickframe
  // window -> 784x552 client; window rect stays outer.
  CHECK(call(U,"GetClientRect",hwnd,E)==1);
  for(int i=0;i<4;i++) guest_read(ctx,E+i*4,r[i]);
  CHECK(r[0]==0&&r[1]==0&&r[2]==784&&r[3]==552);
  CHECK(call(U,"GetWindowRect",hwnd,E)==1);
  for(int i=0;i<4;i++) guest_read(ctx,E+i*4,r[i]);
  CHECK(r[0]==100&&r[1]==50&&r[2]==900&&r[3]==650);
  // Monitor / devices / DWM / metrics / caps all agree.
  uint64_t mon = call(U,"MonitorFromWindow",hwnd,2);
  CHECK(mon!=0);
  CHECK(call(U,"MonitorFromPoint",(uint64_t)100|(200ull<<32),2)==mon);
  CHECK(call(U,"MonitorFromPoint",(uint64_t)5000|(200ull<<32),0)==0);
  std::memset(ctx.mem+E,0,256); guest_write(ctx,E,(uint32_t)104);
  CHECK(call(U,"GetMonitorInfoW",mon,E)==1);
  for(int i=0;i<4;i++) guest_read(ctx,E+4+i*4,r[i]);
  CHECK(r[2]==1920&&r[3]==1080);
  uint32_t mflags=0; guest_read(ctx,E+36,mflags); CHECK(mflags==1);
  std::memset(ctx.mem+E,0,900); guest_write(ctx,E,(uint32_t)840);
  CHECK(call(U,"EnumDisplayDevicesW",0,0,E,0)==1);
  uint16_t dch=0; guest_read(ctx,E+4,dch); CHECK(dch=='\\');
  guest_read(ctx,E+324,mflags); CHECK(mflags==5);  // attached|primary
  std::memset(ctx.mem+E,0,900); guest_write(ctx,E,(uint32_t)840);
  CHECK(call(U,"EnumDisplayDevicesW",0,1,E,0)==0);
  guest_write(ctx,E,(uint32_t)0xdead);
  CHECK(call("dwmapi.dll","DwmIsCompositionEnabled",E)==0);
  guest_read(ctx,E,mflags); CHECK(mflags==1);
  CHECK(call(U,"GetSystemMetrics",0)==1920);
  CHECK(call(U,"GetSystemMetrics",1)==1080);
  CHECK(call(U,"GetSystemMetrics",80)==1);
  CHECK(call("gdi32.dll","GetDeviceCaps",0,8)==1920);
  CHECK(call("gdi32.dll","GetDeviceCaps",0,12)==32);
  // ChangeDisplaySettings: enumerated mode ok, bogus BADMODE (-2).
  std::memset(ctx.mem+E,0,256); guest_write(ctx,E+172,(uint32_t)1920);
  guest_write(ctx,E+176,(uint32_t)1080);
  CHECK(call(U,"ChangeDisplaySettingsW",E,0)==0);
  guest_write(ctx,E+172,(uint32_t)1234);
  CHECK((int64_t)call(U,"ChangeDisplaySettingsW",E,0)==-2);
  // Hooks + map vk + load cursor/icon + messagebox honest fail.
  uint64_t hook = call(U,"SetWindowsHookExW",13,0x140001000,0,0);
  CHECK(hook!=0); CHECK(call(U,"CallNextHookEx",hook,0,0,0)==0);
  CHECK(call(U,"UnhookWindowsHookEx",hook)==1);
  CHECK(call(U,"UnhookWindowsHookEx",hook)==0);
  CHECK(call(U,"MapVirtualKeyW",'A',2)=='A');
  CHECK(call(U,"MapVirtualKeyW",0x1b,0)==1);
  CHECK(call(U,"LoadCursorW",0,32512)!=0);
  CHECK(call(U,"LoadIconW",0,32512)!=0);
  put16(B,"hi"); CHECK(call(U,"MessageBoxW",0,B,B,0)==0);
  // SendInput keyboard -> key state + queue.
  std::memset(ctx.mem+E,0,40); guest_write(ctx,E,(uint32_t)1);
  guest_write(ctx,E+8,(uint16_t)'W'); guest_write(ctx,E+12,(uint32_t)0);
  CHECK(call(U,"SendInput",1,E,40)==1);
  CHECK(call(U,"GetAsyncKeyState",'W')==0x8000);
  CHECK((call(U,"GetKeyState",'W')&0x8001)==0x8001);
  guest_write(ctx,E+12,(uint32_t)2);
  CHECK(call(U,"SendInput",1,E,40)==1);
  CHECK(call(U,"GetAsyncKeyState",'W')==0);
  CHECK(call(U,"SendInput",1,E,10)==0);
  // MSVCP streambuf wchar: setg/sgetc/snextc/xsgetn/gbump.
  const uint64_t buf1=0x5000, ios1=0x5100, data=0x6000, out=0x6800;
  put16(data,"3.5x");
  call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",buf1);
  call(M,"?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z",
       buf1,data,data,data+8);
  CHECK(call(M,"?gptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ",buf1)==data);
  CHECK(call(M,"?sgetc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ",buf1)=='3');
  CHECK(call(M,"?snextc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ",buf1)=='.');
  CHECK(call(M,"?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEA_W_J@Z",
             buf1,out,10)==3);  // ".5x" remaining after snextc consumed '3'
  CHECK(call(M,"?sgetc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ",buf1)
        ==(uint64_t)-1);
  // Put area: setp/sputc/sputn/pptr.
  call(M,"?setp@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W0@Z",
       buf1,out,out+16);
  CHECK(call(M,"?sputc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAG_W@Z",buf1,'Q')=='Q');
  put16(data,"ab");
  CHECK(call(M,"?sputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA_JPEB_W_J@Z",
             buf1,data,2)==2);
  CHECK(call(M,"?pptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ",buf1)==out+6);
  uint16_t ch=0; guest_read(ctx,out,ch); CHECK(ch=='Q');
  // ios state/precision/width/flags/extract double.
  call(M,"??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",ios1,buf1,0);
  CHECK(call(M,"?rdbuf@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBAPEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@2@XZ",ios1)==buf1);
  CHECK(call(M,"?good@ios_base@std@@QEBA_NXZ",ios1)==1);
  CHECK(call(M,"?precision@ios_base@std@@QEAA_J_J@Z",ios1,9)==6);
  CHECK(call(M,"?width@ios_base@std@@QEAA_J_J@Z",ios1,12)==0);
  CHECK(call(M,"?width@ios_base@std@@QEBA_JXZ",ios1)==12);
  uint64_t fl=call(M,"?flags@ios_base@std@@QEBAHXZ",ios1);
  CHECK(call(M,"?unsetf@ios_base@std@@QEAAXH@Z",ios1,1)==fl);
  put16(data," 2.25z");
  call(M,"?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z",
       buf1,data,data,data+12);
  CHECK(call(M,"??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAN@Z",
             ios1,out)==ios1);
  double dv=0; guest_read(ctx,out,dv); CHECK(std::fabs(dv-2.25)<1e-9);
  call(M,"?setstate@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z",ios1,2,0);
  CHECK(call(M,"?fail@ios_base@std@@QEBA_NXZ",ios1)==1);
  CHECK(call(M,"??Bios_base@std@@QEBA_NXZ",ios1)==0);
  // ctype + lockit.
  CHECK(call(M,"?is@?$ctype@D@std@@QEBA_NFD@Z",0x5200,0x18,'A')==1);
  CHECK(call(M,"?is@?$ctype@D@std@@QEBA_NFD@Z",0x5200,0x01,' ')==1);
  call(M,"??0_Lockit@std@@QEAA@H@Z",0x5300,0);
  call(M,"??1_Lockit@std@@QEAA@XZ",0x5300);
  // Guest-visible ctor layout: derived vbptr/vtable preserved, ios
  // fields + _Mystrbuf initialized (device SIGSEGV fault_addr=0 root).
  {
    const uint64_t os=0x9000, sb=0x9200, ios_at=0x9088, vb=0x9300;
    std::memset(ctx.mem+os,0,0x300);
    guest_write(ctx,vb,(int32_t)0); guest_write(ctx,vb+4,(int32_t)0x88);
    guest_write(ctx,os,vb);                    // guest-set vbptr
    guest_write(ctx,ios_at,(uint64_t)0x14000); // guest-set ios vtable
    guest_write(ctx,sb,(uint64_t)0x15000);     // guest-set buf vtable
    call(M,"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",ios_at);
    call(M,"??0?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",os,sb,0);
    call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",sb);
    uint64_t v=0; guest_read(ctx,os,v); CHECK(v==vb);
    guest_read(ctx,ios_at,v); CHECK(v==0x14000);
    guest_read(ctx,sb,v); CHECK(v==0x15000);
    guest_read(ctx,ios_at+0x48,v); CHECK(v==sb);          // _Mystrbuf
    uint32_t st=9; guest_read(ctx,ios_at+0x10,st); CHECK(st==0);
    guest_read(ctx,sb+0x18,v); CHECK(v==sb+8);            // _IGfirst
    guest_read(ctx,sb+0x50,v); CHECK(v==sb+0x48);         // _IGcount
    // Most-derived standalone: vbptr installed when null.
    std::memset(ctx.mem+os,0,0x100);
    call(M,"??0?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",os,sb,1);
    guest_read(ctx,os,v); CHECK(v!=0);
    guest_read(ctx,os+8+0x48,v); CHECK(v==sb);
  }
  // Device shape: wostringstream, vbptr not yet installed at ostream
  // ctor, embedded streambuf at +8, virtual basic_ios at +0x88.
  // Shim must init the real ios (_Mystrbuf), not ios-over-streambuf.
  {
    const uint64_t os=0xa000, sb=os+8, ios_at=os+0x88;
    std::memset(ctx.mem+os,0,0x200);
    call(M,"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",ios_at);
    call(M,"??0?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",os,sb,1);
    call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",sb);
    uint64_t v=0; guest_read(ctx,ios_at+0x48,v); CHECK(v==sb);
    uint32_t st=9; guest_read(ctx,ios_at+0x10,st); CHECK(st==0);
    guest_read(ctx,os,v); CHECK(v!=0);
    int32_t off=0; std::memcpy(&off,(void*)(uintptr_t)(v+4),4); CHECK(off==0x88);
    guest_read(ctx,ios_at+0x40,v); CHECK(v!=0);  // _Ploc
  }
  // Device dispatch #39 shape: wistringstream-ish, stringbuf BELOW
  // istream this, vbptr null, _MostDerived=0, stale last_ios from the
  // previous wostringstream object. Guest read [vbptr+4] -> fault 0x4.
  // Shim must install istream vbtable {0,16}, ios at this+16 with
  // _Mystrbuf=sb, and not reuse the stale ios.
  {
    const uint64_t sb=0xb000, is=sb+0x70, ios_at=is+16;
    std::memset(ctx.mem+sb,0,0x200);
    call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",sb);
    call(M,"??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",is,sb,0);
    uint64_t v=0; guest_read(ctx,is,v); CHECK(v!=0);
    int32_t off=0; std::memcpy(&off,(void*)(uintptr_t)(v+4),4); CHECK(off==16);
    guest_read(ctx,ios_at+0x48,v); CHECK(v==sb);          // _Mystrbuf
    uint32_t st=9; guest_read(ctx,ios_at+0x10,st); CHECK(st==0);
    guest_read(ctx,is+8,v); CHECK(v==0);                   // _Chcount
    // basic_iostream shape: most-derived sets both vbptrs (istream
    // off=24, ostream at +16 off=8) sharing one ios at +24; both
    // base ctors most=0 must preserve vbptrs and set _Mystrbuf=sb.
    const uint64_t io=0xc000, sb2=0xc200, vb1=0xc300, vb2=0xc308;
    std::memset(ctx.mem+io,0,0x400);
    guest_write(ctx,vb1,(int32_t)0); guest_write(ctx,vb1+4,(int32_t)24);
    guest_write(ctx,vb2,(int32_t)0); guest_write(ctx,vb2+4,(int32_t)8);
    guest_write(ctx,io,vb1); guest_write(ctx,io+16,vb2);
    call(M,"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",io+24);
    call(M,"??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",io,sb2,0);
    call(M,"??0?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",io+16,sb2,0);
    guest_read(ctx,io,v); CHECK(v==vb1);
    guest_read(ctx,io+16,v); CHECK(v==vb2);
    guest_read(ctx,io+24+0x48,v); CHECK(v==sb2);
    uint32_t st2=9; guest_read(ctx,io+24+0x10,st2); CHECK(st2==0);
  }

  // Assembly 0x1424a4c80 sequence: istream ctor (vbptr null, most=0),
  // ios_at = this+[vbptr+4], unsetf(1), precision(6), operator bool,
  // get(), istream _D dtor, streambuf dtor. Guest fields must sync.
  {
    const uint64_t sb=0xd000, is=sb+0x70, data=0xd400;
    std::memset(ctx.mem+sb,0,0x200); put16(data,"42");
    call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",sb);
    call(M,"?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z",sb,data,data,data+4);
    uint64_t v=0; guest_read(ctx,sb+0x28,v); CHECK(v==data);      // _Gnext
    uint32_t gc=0; guest_read(ctx,sb+0x48,gc); CHECK(gc==2);      // _Gcount
    call(M,"??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",is,sb,0);
    guest_read(ctx,is,v); CHECK(v!=0);
    int32_t off=0; std::memcpy(&off,(void*)(uintptr_t)(v+4),4);
    const uint64_t ios_at=is+(uint64_t)off; CHECK(off==16);
    call(M,"?unsetf@ios_base@std@@QEAAXH@Z",ios_at,1);
    uint32_t fl=0; guest_read(ctx,ios_at+0x18,fl); CHECK((fl&1)==0);
    call(M,"?precision@ios_base@std@@QEAA_J_J@Z",ios_at,6);
    int64_t pr=0; guest_read(ctx,ios_at+0x20,pr); CHECK(pr==6);
    CHECK(call(M,"??Bios_base@std@@QEBA_NXZ",ios_at)==1);
    CHECK(call(M,"?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ",is)=='4');
    guest_read(ctx,sb+0x28,v); CHECK(v==data+2);                  // _Gnext advanced
    guest_read(ctx,sb+0x48,gc); CHECK(gc==1);
    call(M,"??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ",is);
    call(M,"??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ",sb);
  }
  // Device dispatch #92 shape: reused stack, second istream this
  // overlaps first basic_ios; [this]=stale state bits (3), streambuf
  // [0]=stale stack pointer, ios fields garbage. Ctors must full
  // reinit, not dereference stale vbptr (fault_addr=0x7) or keep
  // stale vtables/fields.
  {
    const uint64_t sb=0x11000, is=sb+0x70, ios_at=is+16;
    std::memset(ctx.mem+sb,0x5a,0x200);
    guest_write(ctx,sb,(uint64_t)0x636782c1f0ULL);  // stale stack vtbl
    guest_write(ctx,is,(uint64_t)3);                // stale state bits
    guest_write(ctx,is+8,(uint64_t)0xdead);
    call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",sb);
    uint64_t v=0; guest_read(ctx,sb,v); CHECK(v!=0x636782c1f0ULL && v!=0);
    guest_read(ctx,sb+0x68,v); CHECK(v==0x5a5a5a5a5a5a5a5aULL); // beyond buf untouched
    call(M,"??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",is,sb,0);
    guest_read(ctx,is,v); CHECK(v!=0 && v!=3);
    int32_t off=0; std::memcpy(&off,(void*)(uintptr_t)(v+4),4); CHECK(off==16);
    guest_read(ctx,ios_at+0x48,v); CHECK(v==sb);
    uint32_t st=9; guest_read(ctx,ios_at+0x10,st); CHECK(st==0);
    guest_read(ctx,ios_at+8,v); CHECK(v==0);        // stale ios field cleared
    guest_read(ctx,is+8,v); CHECK(v==0);            // _Chcount
    // ios ctor on garbage: stale vtbl replaced, fields reinit.
    const uint64_t io2=0x12000;
    std::memset(ctx.mem+io2,0x5a,0x60);
    guest_write(ctx,io2,(uint64_t)7);
    call(M,"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",io2);
    guest_read(ctx,io2,v); CHECK(v!=0 && v!=7);
    guest_read(ctx,io2+8,v); CHECK(v==0);
    guest_read(ctx,io2+0x40,v); CHECK(v!=0);        // _Ploc
  }
  // Device dispatch #760 shape: narrow istream [this] holds a guest
  // vtable whose [vtbl+4]=1; old range check accepted offset 1 and
  // ios landed at this+1. Must stale-clear + install off=16, then
  // narrow streambuf get works with elem=1.
  {
    const uint64_t sb=0x13000, is=sb+0x70, ios_at=is+16, vtbl=0x13800;
    std::memset(ctx.mem+sb,0,0x200);
    guest_write(ctx,vtbl,(1ULL<<32)|0x1234ULL);  // fn ptr + [vtbl+4]=1
    guest_write(ctx,is,vtbl);
    call(M,"??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ",sb);
    call(M,"??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",is,sb,0);
    uint64_t v=0; guest_read(ctx,is,v); CHECK(v!=0 && v!=vtbl);
    int32_t off=0; std::memcpy(&off,(void*)(uintptr_t)(v+4),4); CHECK(off==16);
    guest_read(ctx,ios_at+0x48,v); CHECK(v==sb);
    const uint64_t txt=0x13900; std::memcpy(ctx.mem+txt,"Hi",3);
    call(M,"?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z",sb,txt,txt,txt+2);
    CHECK(call(M,"?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ",is)=='H');
    CHECK(call(M,"?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ",sb)=='i');
  }
  // num_put facet virtual: wostringstream << -123 with no setp yet.
  {
    const uint64_t os=0xe000, sb=os+8, ios_at=os+0x88;
    std::memset(ctx.mem+os,0,0x200);
    call(M,"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",ios_at);
    call(M,"??0?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",os,sb,1);
    call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",sb);
    guest_write(ctx,ctx.gpr[RSP]+0x28,(uint64_t)(int64_t)-123);
    uint64_t r=call(M,"?put@?$num_put@_WU?$char_traits@_W@std@@@std@@QEBA?AV?$ostreambuf_iterator@_WU?$char_traits@_W@std@@@2@V32@AEAV?$basic_ios@_WU?$char_traits@_W@std@@@2@_W_J@Z",0x1234,sb,ios_at,' ');
    CHECK(r==sb);
    uint64_t pb=0,pp=0; guest_read(ctx,sb+0x10,pb); guest_read(ctx,sb+0x30,pp);
    CHECK(pb!=0 && pp-pb==8);
    uint16_t w0=0; guest_read(ctx,pb,w0); CHECK(w0=='-');
  }
  // Identity memory (device): GetCommandLineW non-null wide,
  // CommandLineToArgvW parses quotes/backslashes, argv table readable.
  {
    GuestCtx id; id.identity_mem=true; id.mem=nullptr;
    id.mem_size=(size_t)(1ULL<<48);
    static uint64_t stackbuf[64]; id.gpr[RSP]=(uint64_t)(uintptr_t)stackbuf;
    ShimFn fn=find_shim("kernel32.dll","GetCommandLineW"); CHECK(fn!=nullptr);
    fn(id); uint64_t cmd=id.gpr[RAX]; CHECK(cmd!=0);
    CHECK(((uint16_t*)(uintptr_t)cmd)[0]=='"');
    static uint16_t in[64]; const char* src="\"C:\\\\Games\\\\DevilMayCry5.exe\" -dx11 \"a b\"";
    for(int i=0;;i++){ in[i]=(uint16_t)src[i]; if(!src[i]) break; }
    // argc slot with stale upper bytes (dispatch #994 shape): the
    // shim writes the int32 count only, table is null-terminated,
    // and every entry in [0,argc) is non-null for the guest scan.
    uint64_t argc_slot=0xdeadbeef00000067ULL;
    ShimFn av=find_shim("shell32.dll","CommandLineToArgvW"); CHECK(av!=nullptr);
    id.gpr[RCX]=(uint64_t)(uintptr_t)in; id.gpr[RDX]=(uint64_t)(uintptr_t)&argc_slot;
    av(id); uint64_t table=id.gpr[RAX];
    CHECK(table!=0 && (int32_t)argc_slot==3);
    CHECK((argc_slot>>32)==0xdeadbeefULL);  // adjacent bytes untouched
    for (int i=0;i<3;i++) {
      uint64_t e=0; std::memcpy(&e,(void*)(uintptr_t)(table+i*8),8);
      CHECK(e!=0 && ((uint16_t*)(uintptr_t)e)[0]!=0);
    }
    uint64_t term=1; std::memcpy(&term,(void*)(uintptr_t)(table+24),8);
    CHECK(term==0);
    uint64_t a1=0; std::memcpy(&a1,(void*)(uintptr_t)(table+8),8);
    CHECK(a1 && ((uint16_t*)(uintptr_t)a1)[0]=='-');
  }
  // use_facet assembly (dispatch #53): getloc locale, [locale+8]=Locimp,
  // cmp id,[Locimp+0x18] count, facet=_Facetvec[id] via [Locimp+0x10].
  {
    const uint64_t ios_at=0xf000, loc=0xf100, idobj=0xf120, idobj2=0xf140;
    std::memset(ctx.mem+ios_at,0,0x200);
    call(M,"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",ios_at);
    CHECK(call(M,"?getloc@ios_base@std@@QEBA?AVlocale@2@XZ",ios_at,loc)==loc);
    uint64_t locimp=0; guest_read(ctx,loc+8,locimp); CHECK(locimp!=0);
    uint64_t vec=0,count=0;
    std::memcpy(&vec,(void*)(uintptr_t)(locimp+0x10),8);
    std::memcpy(&count,(void*)(uintptr_t)(locimp+0x18),8);
    CHECK(vec!=0 && count==64);
    uint64_t id1=call(M,"??Bid@locale@std@@QEAA_KXZ",idobj);
    CHECK(id1>=1 && id1<count);
    CHECK(call(M,"??Bid@locale@std@@QEAA_KXZ",idobj)==id1);  // stable
    uint64_t id2=call(M,"??Bid@locale@std@@QEAA_KXZ",idobj2);
    CHECK(id2>=1 && id2<count && id2!=id1);                   // distinct
    uint64_t facet=0; std::memcpy(&facet,(void*)(uintptr_t)(vec+id1*8),8);
    CHECK(facet!=0);
    uint64_t vtbl=0; std::memcpy(&vtbl,(void*)(uintptr_t)facet,8);
    CHECK(vtbl!=0);
    uint64_t gl=call(M,"?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ");
    CHECK(gl==locimp);
    CHECK(call(M,"?_Getcat@?$ctype@_W@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",
               0xf180,loc)!=0);
    uint64_t out=0; guest_read(ctx,0xf180,out); CHECK(out!=0);
    const uint64_t sb=0xf200; std::memset(ctx.mem+sb,0,0x100);
    call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",sb);
    call(M,"?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAXAEBVlocale@2@@Z",sb,loc);
    uint64_t pl=0; guest_read(ctx,sb+0x60,pl); CHECK(pl==loc);
  }
  // Facet vtable width + hidden-return num_put ABI (dispatch #268:
  // garbage target after _Lockit dtor; slot past a 16-entry facet
  // table read adjacent globals). Every slot to 63 must hold the
  // same generic entry, and rcx=retptr/rdx=facet/r8=sb/r9=ios with
  // stack fill+value must write text + iterator {sb,0}.
  {
    const uint64_t os=0x11000, sb=os+8, ios_at=os+0x88, ret=os+0x180;
    std::memset(ctx.mem+os,0,0x200);
    call(M,"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",ios_at);
    call(M,"??0?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z",os,sb,1);
    call(M,"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",sb);
    uint64_t loc=call(M,"?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ");
    uint64_t vec=0; std::memcpy(&vec,(void*)(uintptr_t)(loc+0x10),8);
    uint64_t facet=0; std::memcpy(&facet,(void*)(uintptr_t)(vec+8),8);
    uint64_t vtbl=0; std::memcpy(&vtbl,(void*)(uintptr_t)facet,8);
    uint64_t slot3=0,slot40=0,slot63=0;
    std::memcpy(&slot3,(void*)(uintptr_t)(vtbl+3*8),8);
    std::memcpy(&slot40,(void*)(uintptr_t)(vtbl+40*8),8);
    std::memcpy(&slot63,(void*)(uintptr_t)(vtbl+63*8),8);
    CHECK(slot40==slot3 && slot63==slot3);
    uint64_t refs=0; std::memcpy(&refs,(void*)(uintptr_t)(facet+8),8);
    CHECK(refs>0x1000000);
    guest_write(ctx,ctx.gpr[RSP]+0x28,(uint64_t)' ');
    guest_write(ctx,ctx.gpr[RSP]+0x30,(uint64_t)(int64_t)456);
    uint64_t r=call(M,"?put@?$num_put@_WU?$char_traits@_W@std@@@std@@QEBA?AV?$ostreambuf_iterator@_WU?$char_traits@_W@std@@@2@V32@AEAV?$basic_ios@_WU?$char_traits@_W@std@@@2@_W_J@Z",facet,ret,sb,ios_at);
    CHECK(r==ret);
    uint64_t it=0; guest_read(ctx,ret,it); CHECK(it==sb);
    uint64_t pb=0,pp=0; guest_read(ctx,sb+0x10,pb); guest_read(ctx,sb+0x30,pp);
    CHECK(pb!=0 && pp-pb==6);
    uint16_t w0=0; guest_read(ctx,pb,w0); CHECK(w0=='4');
  }
  // Mega-audit: ios/buf/facet vtables 128 slots, std-stream sb
  // inside its row (was overlapping next stream), grouping
  // hidden-return string valid empty SSO.
  {
    uint64_t iv=recomp_data_import("msvcp140.dll","??_7?$basic_ios@_WU?$char_traits@_W@std@@@std@@6B@");
    uint64_t bv=recomp_data_import("msvcp140.dll","??_7?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@6B@");
    uint64_t s0=0,s100=0; std::memcpy(&s0,(void*)(uintptr_t)iv,8);
    std::memcpy(&s100,(void*)(uintptr_t)(iv+100*8),8); CHECK(s100==s0);
    std::memcpy(&s0,(void*)(uintptr_t)(bv+3*8),8);
    std::memcpy(&s100,(void*)(uintptr_t)(bv+100*8),8); CHECK(s100==s0);
    uint64_t cout_=recomp_data_import("msvcp140.dll","?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A");
    uint64_t cerr_=recomp_data_import("msvcp140.dll","?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A");
    CHECK(cerr_-cout_>=0x200);
    const uint64_t ret=0x12000; std::memset(ctx.mem+ret,0xAB,32);
    call(M,"?put@?$num_put@_WU?$char_traits@_W@std@@@std@@QEBA?AV?$ostreambuf_iterator@_WU?$char_traits@_W@std@@@2@V32@AEAV?$basic_ios@_WU?$char_traits@_W@std@@@2@_W_J@Z",0,ret,0,0);
    uint64_t cap=0; guest_read(ctx,ret+24,cap); CHECK(cap==15);
  }
  // Exact dispatch #55 regression sequence: getloc temp locale,
  // guest dtor call [[_Ptr]+0x10] (_Locimp::_Decref) must return
  // nullptr (was '.' 0x2e from generic facet fallthrough, guest
  // dereferenced it at 0x1400357b3 fault_addr=0x2e), facet
  // _Incref/_Decref slots, then num_put hidden-return iterator and
  // slot-aware string/char facet returns.
  {
    const uint64_t ios_at=0x13000, loc=0x13100, ret=0x13200;
    std::memset(ctx.mem+ios_at,0,0x300);
    call(M,"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ",ios_at);
    CHECK(call(M,"?getloc@ios_base@std@@QEBA?AVlocale@2@XZ",ios_at,loc)==loc);
    uint64_t locimp=0; guest_read(ctx,loc+8,locimp); CHECK(locimp!=0);
    uint64_t lvtbl=0; std::memcpy(&lvtbl,(void*)(uintptr_t)locimp,8);
    uint64_t lslot1=0,lslot2=0,lslot3=0;
    std::memcpy(&lslot1,(void*)(uintptr_t)(lvtbl+8),8);
    std::memcpy(&lslot2,(void*)(uintptr_t)(lvtbl+16),8);
    std::memcpy(&lslot3,(void*)(uintptr_t)(lvtbl+24),8);
    CHECK(lslot2!=lslot3 || lslot2==0);  // host: synth weak absent (0); device: distinct VAs
    CHECK(call(M,"?_Decref@facet@locale@std@@UEAAPEAV123@XZ",locimp)==0);
    CHECK(call(M,"?_Incref@facet@locale@std@@UEAAXXZ",locimp)==locimp);
    uint64_t vec=0; std::memcpy(&vec,(void*)(uintptr_t)(locimp+0x10),8);
    uint64_t facet=0; std::memcpy(&facet,(void*)(uintptr_t)(vec+8),8);
    uint64_t fvtbl=0; std::memcpy(&fvtbl,(void*)(uintptr_t)facet,8);
    uint64_t fslot1=0,fslot2=0;
    std::memcpy(&fslot1,(void*)(uintptr_t)(fvtbl+8),8);
    std::memcpy(&fslot2,(void*)(uintptr_t)(fvtbl+16),8);
    CHECK(fslot1==lslot1 && fslot2==lslot2);
    CHECK(call(M,"?_Decref@facet@locale@std@@UEAAPEAV123@XZ",facet)==0);
    // Slot returns: decimal '.', thousands ',', grouping/truename
    // empty SSO string with rax=retptr, toupper char.
    CHECK(call(M,"?facet_slot3@std@@YAXXZ",facet,ret)=='.');
    CHECK(call(M,"?facet_slot4@std@@YAXXZ",facet,ret)==',');
    std::memset(ctx.mem+ret,0xAB,32);
    CHECK(call(M,"?facet_slot5@std@@YAXXZ",facet,ret)==ret);
    uint64_t cap=0; guest_read(ctx,ret+24,cap); CHECK(cap==15);
    std::memset(ctx.mem+ret,0xAB,32);
    CHECK(call(M,"?facet_slot6@std@@YAXXZ",facet,ret)==ret);
    guest_read(ctx,ret+24,cap); CHECK(cap==15);
    CHECK(call(M,"?facet_slot6@std@@YAXXZ",facet,'a')=='A');
    CHECK(call(M,"?facet_slot7@std@@YAXXZ",facet,'A')=='a');
  }
  std::printf("[shim-batch2] %d checks, %d fails\n", checks, fails);
  return fails ? 1 : 0;
}
