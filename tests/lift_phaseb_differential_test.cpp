// Synthetic equivalents of guest semantics (RVAs 0x29bc tail, 0x1030,
// 0x27fd840, 0x2802900 core). No game assembly/code reproduced; mocks only.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
static int pass=0,total=0;
static void check(const char*name,bool ok){total++;printf("%s %s\n",name,ok?"PASS":"FAIL");if(ok)pass++;}

// ---- fn1: wide-string duplicate tail ----
// scan len; LocalAlloc(0x40,2*(len+1)); null->null; copy(dest,len+1,src)
// HRESULT<0 -> LocalFree(dest), return null; else return dest.
struct Fn1Log{uint32_t flags=0;uint64_t bytes=0,count=0;int allocs=0,frees=0,copies=0;};
static uint16_t fn1buf[8192];
static void* fn1_lifted(const uint16_t*s,bool alloc_ok,int32_t copy_hr,Fn1Log&log){
  uint64_t rcx=~0ULL;const uint16_t*rdi=s;
  while(rcx){uint16_t v=*rdi++;rcx--;if(v==0)break;}
  uint64_t len=(~rcx)-1,bytes=(~rcx)*2;
  log.flags=0x40;log.bytes=bytes;log.allocs++;
  void*dest=alloc_ok?(void*)fn1buf:nullptr;
  if(!dest)return nullptr;
  log.count=len+1;log.copies++;
  // copy semantics: count wide chars incl NUL
  memcpy(dest,s,(len+1)*2);
  if(copy_hr<0){log.frees++;return nullptr;}
  return dest;
}
static void test_fn1(){
  std::vector<std::vector<uint16_t>> cases={{0},{'A',0},{'D','M','C','5',0}};
  std::vector<uint16_t> uni={0x09AC,0x09BE,0xFFFF,0xD83D,0xDE00,0};cases.push_back(uni);
  std::vector<uint16_t> lng(1000,'x');lng.push_back(0);cases.push_back(lng);
  std::vector<uint16_t> mx(4095,'y');mx.push_back(0);cases.push_back(mx);
  int i=0;
  for(auto&c:cases)for(int mode=0;mode<3;mode++){ // 0 ok,1 alloc fail,2 copy fail
    Fn1Log log;memset(fn1buf,0xAA,sizeof(fn1buf));
    void*r=fn1_lifted(c.data(),mode!=1,mode==2?-2147467259:0,log);
    uint64_t len=c.size()-1;
    bool ok=log.flags==0x40&&log.bytes==2*(len+1)&&log.allocs==1;
    if(mode==0)ok=ok&&r==fn1buf&&log.count==len+1&&log.copies==1&&log.frees==0&&memcmp(fn1buf,c.data(),(len+1)*2)==0;
    if(mode==1)ok=ok&&r==nullptr&&log.copies==0&&log.frees==0;
    if(mode==2)ok=ok&&r==nullptr&&log.copies==1&&log.frees==1&&log.count==len+1;
    char n[64];snprintf(n,sizeof n,"fn1 case%d mode%d len=%llu",i,mode,(unsigned long long)len);
    check(n,ok);
  }
  (void)i;
}

// ---- fn2 RVA 0x1030: selector + GetProcAddress + indirect calls + globals ----
struct Fn2{
  void* g350=nullptr;void* g358=nullptr;void* g360=nullptr;void* g368=nullptr;
  int memsets=0;uint64_t memset_size=0;std::vector<uint32_t> indirect_args;
  // mock config
  void* proc0=nullptr;void* proc1=nullptr;void* stage1=nullptr;
  int32_t stage2=0;void* res_a=nullptr;void* res_b=nullptr;int stage=0;
  void* getproc(int which){return which==0?proc0:proc1;}
  void* indirect(uint32_t arg){
    indirect_args.push_back(arg);
    if(arg==0x150e828u)return stage1;
    if(arg==0x33c7358cu)return res_a;
    if(arg==0x593e8644u)return res_b;
    return nullptr;
  }
  int32_t indirect2(){indirect_args.push_back(0x150e828u);return stage2;} // ecx unchanged
  int32_t run(int32_t edx){
    if(edx==0){
      g350=getproc(0);
      if(!g350)return -1;
      void*r=indirect(0x150e828u);
      if(!r){g350=nullptr;return -1;}
      int32_t e=indirect2();
      if(e!=0){g350=nullptr;return e;}
      g360=indirect(0x33c7358cu);
      g368=indirect(0x593e8644u);
      // faithful: zero both unless g360!=0 && g368==0
      if(g360==nullptr||g368!=nullptr){g360=nullptr;g368=nullptr;}
    }else if(edx==1){
      g358=getproc(1);
      if(!g358)return -1;
    }
    memsets++;memset_size=0x9a0;
    return 0;
  }
};
static void test_fn2(){
  char sentinel;
  {Fn2 f;check("fn2 sel0 no proc -> -1, no memset",f.run(0)==-1&&f.g350==nullptr&&f.memsets==0);}
  {Fn2 f;f.proc0=&sentinel;check("fn2 sel0 stage1 null -> -1 g350 cleared",f.run(0)==-1&&f.g350==nullptr&&f.memsets==0);}
  {Fn2 f;f.proc0=&sentinel;f.stage1=&sentinel;f.stage2=7;
   check("fn2 sel0 stage2=7 -> 7 g350 cleared",f.run(0)==7&&f.g350==nullptr&&f.memsets==0);}
  {Fn2 f;f.proc0=&sentinel;f.stage1=&sentinel;f.res_a=&sentinel;f.res_b=&sentinel;
   bool ok=f.run(0)==0&&f.g350==&sentinel&&f.g360==nullptr&&f.g368==nullptr&&f.memsets==1&&f.memset_size==0x9a0;
   check("fn2 sel0 both results -> zeroed + memset",ok);}
  {Fn2 f;f.proc0=&sentinel;f.stage1=&sentinel;f.res_a=&sentinel;f.res_b=nullptr;
   check("fn2 sel0 res_b null -> g360 kept (faithful quirk)",f.run(0)==0&&f.g360==&sentinel&&f.g368==nullptr);}
  {Fn2 f;f.proc0=&sentinel;f.stage1=&sentinel;f.res_a=nullptr;f.res_b=&sentinel;
   check("fn2 sel0 res_a null -> both zeroed",f.run(0)==0&&f.g360==nullptr&&f.g368==nullptr);}
  {Fn2 f;check("fn2 sel1 no proc -> -1 no memset",f.run(1)==-1&&f.memsets==0);}
  {Fn2 f;f.proc1=&sentinel;check("fn2 sel1 ok -> 0 memset",f.run(1)==0&&f.g358==&sentinel&&f.memsets==1);}
  {Fn2 f;check("fn2 sel2 -> 0 memset only",f.run(2)==0&&f.memsets==1&&f.indirect_args.empty());}
  {Fn2 f;check("fn2 sel-1 -> 0 memset only",f.run(-1)==0&&f.memsets==1);}
}

// ---- fn3 RVA 0x27fd840: cleanup/destructor order ----
struct Fn3Obj{void*f70=nullptr;void*f68=nullptr;uint8_t b78=1;void*f80=nullptr;};
static std::vector<std::string> fn3_lifted(Fn3Obj&o){
  std::vector<std::string> log;
  log.push_back("enterCS");log.push_back("remove(f80)");log.push_back("leaveCS");
  o.b78=0;
  if(o.f70){log.push_back("unregister(f70)");o.f70=nullptr;}
  if(o.f68){log.push_back("vcall+0x10(f68)");o.f68=nullptr;}
  log.push_back("dtor28a");log.push_back("dtor28b");log.push_back("dtor48a");log.push_back("tail dtor48b");
  return log;
}
static void test_fn3(){
  char s;
  for(int mask=0;mask<4;mask++){
    Fn3Obj o;o.f70=(mask&1)?&s:nullptr;o.f68=(mask&2)?&s:nullptr;o.f80=&s;
    auto log=fn3_lifted(o);
    std::vector<std::string> want={"enterCS","remove(f80)","leaveCS"};
    if(mask&1)want.push_back("unregister(f70)");
    if(mask&2)want.push_back("vcall+0x10(f68)");
    want.insert(want.end(),{"dtor28a","dtor28b","dtor48a","tail dtor48b"});
    char n[64];snprintf(n,sizeof n,"fn3 mask%d order+nulling",mask);
    check(n,log==want&&o.f70==nullptr&&o.f68==nullptr&&o.b78==0);
  }
}

// ---- fn4 RVA 0x2802900 core: raw-input scan + register ----
struct RawDev{uint16_t page,usage;uint32_t flags;void*hwnd;};
struct Fn4Out{void*hwnd=nullptr;uint32_t flags=0;RawDev reg{};int reg_calls=0;uint32_t reg_count=0,reg_cbsize=0;};
static Fn4Out fn4_lifted(const std::vector<RawDev>&devs,int32_t reported,void*engine_hwnd){
  Fn4Out o;o.hwnd=nullptr;o.flags=0; // [rsi+98]=r13(0), [rsi+a0]=0 first
  if(reported>0){
    int64_t count=reported;
    for(int64_t i=0;i<count&&i<(int64_t)devs.size();i++){
      if(devs[i].page==1&&devs[i].usage==2){o.hwnd=devs[i].hwnd;o.flags=devs[i].flags;break;}
    }
  }
  o.reg={1,2,0x2100,engine_hwnd};o.reg_calls=1;o.reg_count=1;o.reg_cbsize=0x10;
  return o;
}
static void test_fn4(){
  char h1,h2,eng;
  auto base=[&](Fn4Out&o){return o.reg.page==1&&o.reg.usage==2&&o.reg.flags==0x2100&&o.reg.hwnd==&eng&&o.reg_calls==1&&o.reg_count==1&&o.reg_cbsize==0x10;};
  {auto o=fn4_lifted({},0,&eng);check("fn4 count0 -> no store, register mouse",o.hwnd==nullptr&&o.flags==0&&base(o));}
  {auto o=fn4_lifted({{1,2,9,&h1}},-1,&eng);check("fn4 count-1 -> no scan",o.hwnd==nullptr&&base(o));}
  {auto o=fn4_lifted({{1,6,3,&h1},{2,2,4,&h2}},2,&eng);check("fn4 no page1/usage2 match",o.hwnd==nullptr&&o.flags==0&&base(o));}
  {auto o=fn4_lifted({{1,2,0x111,&h1},{1,2,0x222,&h2}},2,&eng);check("fn4 first match wins",o.hwnd==&h1&&o.flags==0x111&&base(o));}
  {auto o=fn4_lifted({{1,6,3,&h1},{1,2,0x333,&h2}},2,&eng);check("fn4 later match stored",o.hwnd==&h2&&o.flags==0x333&&base(o));}
  {auto o=fn4_lifted({{1,2,5,&h1}},1,&eng);check("fn4 single match",o.hwnd==&h1&&o.flags==5&&base(o));}
}

// ---- fn4 tail RVA 0x2802a3f-0x2802abd: TLS static-init guard + insert ----
// gs:[0x58] TLS array[index]+4 epoch vs global guard; guard>epoch -> init-once
// helper (guard==-1 already done, else counter=0 + init-end), then lock xadd
// counter by 1, pair={old+1}, local{vtable,this}; insert(); out!=null ->
// vcall+0x20(out, out!=&local), out=0; IAT440; ee0; 31d0; saved!=null -> free;
// cookie check -> ret.
struct Fn4Tail{
  int32_t guard=0, epoch=0; uint64_t counter=0;
  int init_begin=0,init_end=0,inserts=0,vcalls=0,iat440=0,ee0=0,c31d0=0,frees=0;
  uint64_t pair=0; int vcall_arg=-1; bool cookie_ok=true;
  void* out_mode=nullptr; void* saved=nullptr; // out_mode: 0 null,1 &local,2 other
  int run(){
    if(guard>epoch){ init_begin++; if(guard!=-1){counter=0;init_end++;} }
    uint64_t old=counter; counter+=1; pair=old+1; inserts++;
    void* local=(void*)this; void* out=out_mode==(void*)1?local:out_mode;
    if(out){vcalls++;vcall_arg=(out!=local)?1:0;out=nullptr;}
    iat440++;ee0++;c31d0++;
    if(saved)frees++;
    return cookie_ok?0:-1;
  }
};
static void test_fn4tail(){
  char s;
  {Fn4Tail f;f.guard=0;f.epoch=0;f.counter=5;
   check("fn4tail guard==epoch no init, pair=6",f.run()==0&&f.init_begin==0&&f.pair==6&&f.counter==6&&f.inserts==1);}
  {Fn4Tail f;f.guard=-1;f.epoch=0;f.counter=9;
   check("fn4tail guard<epoch no init",f.run()==0&&f.init_begin==0&&f.pair==10);}
  {Fn4Tail f;f.guard=3;f.epoch=1;f.counter=77;
   check("fn4tail guard>epoch init-once counter reset pair=1",f.run()==0&&f.init_begin==1&&f.init_end==1&&f.pair==1&&f.counter==1);}
  {Fn4Tail f;f.guard=3;f.epoch=1;f.out_mode=(void*)1;
   check("fn4tail out==&local vcall arg0",f.run()==0&&f.vcalls==1&&f.vcall_arg==0);}
  {Fn4Tail f;f.out_mode=&s;
   check("fn4tail out other vcall arg1 (setne)",f.run()==0&&f.vcalls==1&&f.vcall_arg==1);}
  {Fn4Tail f;f.out_mode=nullptr;
   check("fn4tail out null no vcall, calls still run",f.run()==0&&f.vcalls==0&&f.iat440==1&&f.ee0==1&&f.c31d0==1);}
  {Fn4Tail f;f.saved=&s;
   check("fn4tail saved nonnull freed once",f.run()==0&&f.frees==1);}
  {Fn4Tail f;f.cookie_ok=false;
   check("fn4tail cookie mismatch fails (no silent ret)",f.run()==-1);}
}
int main(){test_fn1();test_fn2();test_fn3();test_fn4();test_fn4tail();
  printf("differential %d/%d\n",pass,total);return pass==total?0:1;}
