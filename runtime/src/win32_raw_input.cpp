#include "dmc5rt/raw_input.h"
#include "dmc5rt/window.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace dmc5rt {
namespace {
constexpr uint64_t kKeyboard = 0x71000001ull;
constexpr uint64_t kMouse = 0x71000002ull;
constexpr uint64_t kGamepad = 0x71000003ull;  // virtual HID gamepad
constexpr uint32_t kDeviceListEntrySize = 16;
constexpr uint32_t kRawHeaderSize = 24;
constexpr uint32_t kRawInputSize = 48;
constexpr uint32_t kDeviceInfoSize = 32;
constexpr uint32_t kRidiDeviceName = RIDI_DEVICENAME;
constexpr uint32_t kRidiDeviceInfo = RIDI_DEVICEINFO;
struct Registration {
  uint16_t page = 0, usage = 0;
  uint32_t flags = 0;
  uint64_t target = 0;
};
struct RawRecord {
  uint64_t handle = 0;
  uint32_t type = 0;
  uint64_t device = 0;
  uint64_t wparam = 0;
  std::array<uint8_t, kRawInputSize> bytes{};
  uint32_t size = kRawInputSize;
};
struct Notification { uint64_t handle=0, recipient=0; };
std::mutex g_raw_mutex;
std::vector<Registration> g_registrations;
std::deque<RawRecord> g_records;
std::unordered_map<uint64_t, Notification> g_notifications;
uint64_t g_next_raw = 0x72000000ull;
uint64_t g_next_notification = 0x73000000ull;
bool g_mouse_present = true;
bool g_keyboard_present = true;
bool g_gamepad_present = true;  // virtual touch pad always exists
bool device_present(uint32_t type) {
  return type == RIM_TYPEMOUSE ? g_mouse_present :
         type == RIM_TYPEKEYBOARD ? g_keyboard_present :
         type == RIM_TYPEHID ? g_gamepad_present : false;
}
uint64_t device_handle(uint32_t type) {
  return type == RIM_TYPEMOUSE ? kMouse :
         type == RIM_TYPEKEYBOARD ? kKeyboard :
         type == RIM_TYPEHID ? kGamepad : 0;
}
uint16_t device_usage(uint32_t type) {
  // HID usage page 1: mouse=2, gamepad=5, keyboard=6.
  return type == RIM_TYPEMOUSE ? 2 :
         type == RIM_TYPEKEYBOARD ? 6 :
         type == RIM_TYPEHID ? 5 : 0;
}

template<class T> bool read_at(GuestCtx& c,uint64_t a,T& v){return guest_read(c,a,v);}
template<class T> bool write_at(GuestCtx& c,uint64_t a,const T& v){return guest_write(c,a,v);}
bool has_registration(uint16_t page,uint16_t usage,Registration& out) {
  for(const auto& r:g_registrations) {
    if(r.page==page && (r.usage==usage || (r.flags&RIDEV_PAGEONLY))) {out=r;return true;}
  }
  return false;
}
uint64_t add_record(uint32_t type,uint64_t device,uint64_t wparam,
                    const uint8_t* payload,uint32_t payload_size) {
  RawRecord rec;
  rec.handle=g_next_raw;
  g_next_raw+=0x10;
  rec.type=type; rec.device=device; rec.wparam=wparam;
  rec.size=kRawHeaderSize+payload_size;
  uint32_t size=rec.size;
  std::memcpy(rec.bytes.data(),&type,4);
  std::memcpy(rec.bytes.data()+4,&size,4);
  std::memcpy(rec.bytes.data()+8,&device,8);
  std::memcpy(rec.bytes.data()+16,&wparam,8);
  if(payload_size) std::memcpy(rec.bytes.data()+kRawHeaderSize,payload,payload_size);
  g_records.push_back(rec);
  while(g_records.size()>256) g_records.pop_front();
  return rec.handle;
}
void s_register_raw(GuestCtx& c) {
  const uint64_t ptr=c.gpr[RCX]; const uint32_t count=static_cast<uint32_t>(c.gpr[RDX]);
  const uint32_t cb=static_cast<uint32_t>(c.gpr[8]);
  if(cb!=16 || count>64 || (count && !guest_range(c,ptr,static_cast<size_t>(count)*16))) {c.gpr[RAX]=0;return;}
  std::lock_guard<std::mutex> lock(g_raw_mutex);
  for(uint32_t i=0;i<count;i++) {
    uint16_t page=0,usage=0; uint32_t flags=0; uint64_t target=0;
    const uint64_t p=ptr+i*16;
    if(!read_at(c,p,page)||!read_at(c,p+2,usage)||!read_at(c,p+4,flags)||!read_at(c,p+8,target)){c.gpr[RAX]=0;return;}
    if(flags&RIDEV_REMOVE) {
      if(target || page==0 || usage==0){c.gpr[RAX]=0;return;}
      g_registrations.erase(std::remove_if(g_registrations.begin(),g_registrations.end(),
        [&](const Registration&r){return r.page==page&&r.usage==usage;}),g_registrations.end());
      continue;
    }
    auto it=std::find_if(g_registrations.begin(),g_registrations.end(),
      [&](const Registration&r){return r.page==page&&r.usage==usage;});
    Registration value{page,usage,flags,target};
    if(it==g_registrations.end()) g_registrations.push_back(value); else *it=value;
  }
  c.gpr[RAX]=1;
  { static int logs=0; if(logs++<16)
      std::fprintf(stderr,"checkpoint input_raw RegisterRawInputDevices count=%u regs=%zu\n",
                   count,g_registrations.size()); }
}
void s_get_raw_data(GuestCtx& c) {
  const uint64_t handle=c.gpr[RCX]; const uint32_t command=static_cast<uint32_t>(c.gpr[RDX]);
  const uint64_t data=c.gpr[8], size_ptr=c.gpr[9];
  uint64_t header_arg=0;
  if(!guest_read(c,c.gpr[RSP]+0x28,header_arg)){c.gpr[RAX]=0xffffffffull;return;}
  if(header_arg!=kRawHeaderSize || (command!=RID_INPUT && command!=RID_HEADER)){c.gpr[RAX]=0xffffffffull;return;}
  std::lock_guard<std::mutex> lock(g_raw_mutex);
  auto it=std::find_if(g_records.begin(),g_records.end(),[&](const RawRecord&r){return r.handle==handle;});
  if(it==g_records.end()){c.gpr[RAX]=0xffffffffull;return;}
  const uint32_t required=command==RID_HEADER?kRawHeaderSize:it->size;
  uint32_t capacity=0;
  if(!read_at(c,size_ptr,capacity)){c.gpr[RAX]=0xffffffffull;return;}
  if(!data){write_at(c,size_ptr,required);c.gpr[RAX]=0;return;}
  if(capacity<required){write_at(c,size_ptr,required);c.gpr[RAX]=0xffffffffull;return;}
  if(!guest_range(c,data,required)){c.gpr[RAX]=0xffffffffull;return;}
  std::memcpy(c.mem+data,it->bytes.data(),required);
  write_at(c,size_ptr,required);
  c.gpr[RAX]=required;
}
void s_get_device_list(GuestCtx& c) {
  const uint64_t list=c.gpr[RCX], count_ptr=c.gpr[RDX];
  uint32_t cb=static_cast<uint32_t>(c.gpr[8]), count=0;
  if(cb!=kDeviceListEntrySize || !read_at(c,count_ptr,count)){c.gpr[RAX]=0xffffffffull;return;}
  std::lock_guard<std::mutex> lock(g_raw_mutex);
  const uint32_t required=(g_mouse_present?1u:0u)+(g_keyboard_present?1u:0u)+(g_gamepad_present?1u:0u);
  if(!list){write_at(c,count_ptr,required);c.gpr[RAX]=required;return;}
  if(count<required){write_at(c,count_ptr,required);c.gpr[RAX]=0xffffffffull;return;}
  if(!guest_range(c,list,required*kDeviceListEntrySize)){c.gpr[RAX]=0xffffffffull;return;}
  uint32_t index=0;
  if(g_mouse_present){write_at(c,list+index*16,kMouse);write_at(c,list+index*16+8,RIM_TYPEMOUSE);++index;}
  if(g_keyboard_present){write_at(c,list+index*16,kKeyboard);write_at(c,list+index*16+8,RIM_TYPEKEYBOARD);++index;}
  if(g_gamepad_present){write_at(c,list+index*16,kGamepad);write_at(c,list+index*16+8,RIM_TYPEHID);++index;}
  write_at(c,count_ptr,required); c.gpr[RAX]=required;
}
void s_get_registered(GuestCtx& c) {
  const uint64_t list=c.gpr[RCX], count_ptr=c.gpr[RDX];
  const uint32_t cb=static_cast<uint32_t>(c.gpr[8]); uint32_t count=0;
  if(cb!=16 || !read_at(c,count_ptr,count)){c.gpr[RAX]=0xffffffffull;return;}
  std::lock_guard<std::mutex> lock(g_raw_mutex);
  const uint32_t required=static_cast<uint32_t>(g_registrations.size());
  if(!list){write_at(c,count_ptr,required);c.gpr[RAX]=required;return;}
  if(count<required){write_at(c,count_ptr,required);c.gpr[RAX]=0xffffffffull;return;}
  if(!guest_range(c,list,static_cast<size_t>(required)*16)){c.gpr[RAX]=0xffffffffull;return;}
  for(uint32_t i=0;i<required;i++){
    const auto&r=g_registrations[i]; const uint64_t p=list+i*16;
    write_at(c,p,r.page);write_at(c,p+2,r.usage);write_at(c,p+4,r.flags);write_at(c,p+8,r.target);
  }
  write_at(c,count_ptr,required);c.gpr[RAX]=required;
}
void s_get_device_info(GuestCtx& c) {
  const uint64_t device=c.gpr[RCX]; const uint32_t command=static_cast<uint32_t>(c.gpr[RDX]);
  const uint64_t data=c.gpr[8], size_ptr=c.gpr[9]; uint32_t size=0;
  if(!read_at(c,size_ptr,size)){c.gpr[RAX]=0xffffffffull;return;}
  std::lock_guard<std::mutex> lock(g_raw_mutex);
  const uint32_t dev_type=device==kMouse?RIM_TYPEMOUSE:
      device==kKeyboard?RIM_TYPEKEYBOARD:RIM_TYPEHID;
  if((device!=kMouse && device!=kKeyboard && device!=kGamepad) ||
     !device_present(dev_type)){
    c.gpr[RAX]=0xffffffffull;return;
  }
  if(command==kRidiDeviceName){
    const char16_t* name=device==kMouse?u"\\\\?\\ROOT#VIRTUALMOUSE":device==kKeyboard?u"\\\\?\\ROOT#VIRTUALKEYBOARD":u"\\\\?\\ROOT#VIRTUALGAMEPAD";
    const uint32_t required=static_cast<uint32_t>(std::char_traits<char16_t>::length(name)+1);
    if(!data){write_at(c,size_ptr,required);c.gpr[RAX]=0;return;}
    if(size<required || !guest_range(c,data,static_cast<size_t>(required)*2)){write_at(c,size_ptr,required);c.gpr[RAX]=0xffffffffull;return;}
    std::memcpy(c.mem+data,name,static_cast<size_t>(required)*2);write_at(c,size_ptr,required);c.gpr[RAX]=required;return;
  }
  if(command==kRidiDeviceInfo){
    if(!data){write_at(c,size_ptr,kDeviceInfoSize);c.gpr[RAX]=0;return;}
    uint32_t cb=0;if(!read_at(c,data,cb)||cb<kDeviceInfoSize||size<kDeviceInfoSize||!guest_range(c,data,kDeviceInfoSize)){c.gpr[RAX]=0xffffffffull;return;}
    const uint32_t type=dev_type;
    write_at(c,data+4,type);
    if(type==RIM_TYPEMOUSE){write_at(c,data+8,uint32_t{1});write_at(c,data+12,uint32_t{5});write_at(c,data+16,uint32_t{120});write_at(c,data+20,uint32_t{1});}
    else if(type==RIM_TYPEHID){write_at(c,data+8,uint32_t{0});write_at(c,data+12,uint32_t{0});write_at(c,data+16,uint32_t{1});write_at(c,data+20,uint16_t{1});write_at(c,data+22,uint16_t{5});}
    else {write_at(c,data+8,uint32_t{1});write_at(c,data+12,uint32_t{0});write_at(c,data+16,uint32_t{0});write_at(c,data+20,uint32_t{12});write_at(c,data+24,uint32_t{3});write_at(c,data+28,uint32_t{104});}
    write_at(c,size_ptr,kDeviceInfoSize);c.gpr[RAX]=kDeviceInfoSize;return;
  }
  c.gpr[RAX]=0xffffffffull;
}
void s_register_notification(GuestCtx& c) {
  const uint64_t recipient=c.gpr[RCX], filter=c.gpr[RDX];
  uint32_t size=0,type=0;
  if(!read_at(c,filter,size)||!read_at(c,filter+4,type)||size<12){c.gpr[RAX]=0;return;}
  std::lock_guard<std::mutex> lock(g_raw_mutex);
  const uint64_t h=g_next_notification;g_next_notification+=0x10;
  g_notifications.emplace(h,Notification{h,recipient});c.gpr[RAX]=h;
}
void s_unregister_notification(GuestCtx& c) {
  std::lock_guard<std::mutex> lock(g_raw_mutex);
  c.gpr[RAX]=g_notifications.erase(c.gpr[RCX])?1:0;
}
} // namespace

void raw_input_emit_keyboard(uint64_t hwnd,uint16_t vk,uint16_t make_code,bool down,uint16_t repeat,uint16_t extra_flags) {
  Registration reg; uint64_t handle=0,target=0;
  {
    std::lock_guard<std::mutex> lock(g_raw_mutex);
    if(!g_keyboard_present || !has_registration(1,6,reg)) return;
    uint8_t payload[16]{};
    const uint16_t flags=(down?0:1)|extra_flags;
    const uint32_t message=down?WM_KEYDOWN:WM_KEYUP;
    std::memcpy(payload,&make_code,2);std::memcpy(payload+2,&flags,2);
    std::memcpy(payload+6,&vk,2);std::memcpy(payload+8,&message,4);
    const uint32_t extra_information=0;
    std::memcpy(payload+12,&extra_information,4);
    (void)repeat;  // Win32 RAWKEYBOARD carries no repeat-count field.
    handle=add_record(RIM_TYPEKEYBOARD,kKeyboard,0,payload,sizeof(payload));
    target=reg.target?reg.target:hwnd;
    { static int logs=0; if(logs++<24)
        std::fprintf(stderr,"checkpoint input_raw keyboard vk=0x%x make=0x%x down=%d target=0x%llx\n",
                     vk,make_code,down?1:0,(unsigned long long)target); }
  }
  post_virtual_message(target,WM_INPUT,0,handle);
}
void raw_input_emit_mouse(uint64_t hwnd,int32_t x,int32_t y,uint16_t button_flags,
                          uint16_t button_data,uint32_t buttons) {
  Registration reg; uint64_t handle=0,target=0;
  {
    std::lock_guard<std::mutex> lock(g_raw_mutex);
    if(!g_mouse_present || !has_registration(1,2,reg)) return;
    uint8_t payload[24]{};
    const uint16_t mouse_flags=0;  // relative movement
    std::memcpy(payload,&mouse_flags,2);
    std::memcpy(payload+4,&button_flags,2);std::memcpy(payload+6,&button_data,2);
    std::memcpy(payload+8,&buttons,4);std::memcpy(payload+12,&x,4);std::memcpy(payload+16,&y,4);
    handle=add_record(RIM_TYPEMOUSE,kMouse,0,payload,sizeof(payload));
    target=reg.target?reg.target:hwnd;
  }
  post_virtual_message(target,WM_INPUT,0,handle);
}

bool raw_input_set_device_present(uint32_t type, bool present) {
  const uint16_t usage=device_usage(type);
  const uint64_t device=device_handle(type);
  if(!usage || !device) return false;
  std::vector<uint64_t> recipients;
  {
    std::lock_guard<std::mutex> lock(g_raw_mutex);
    bool& current=type==RIM_TYPEMOUSE?g_mouse_present:type==RIM_TYPEKEYBOARD?g_keyboard_present:g_gamepad_present;
    if(current==present) return false;
    current=present;
    for(const auto& registration:g_registrations) {
      if(registration.page==1 && registration.usage==usage &&
         (registration.flags&RIDEV_DEVNOTIFY)) recipients.push_back(registration.target);
    }
  }
  const uint64_t change=present?GIDC_ARRIVAL:GIDC_REMOVAL;
  for(uint64_t recipient:recipients)
    post_virtual_message(recipient,WM_INPUT_DEVICE_CHANGE,change,device);
  return true;
}

void reset_raw_input_for_test() {
  std::lock_guard<std::mutex> lock(g_raw_mutex);
  g_registrations.clear();g_records.clear();g_notifications.clear();
  g_mouse_present=true;g_keyboard_present=true;g_gamepad_present=true;
  g_next_raw=0x72000000ull;g_next_notification=0x73000000ull;
}
void register_user32_raw_input_shims() {
  register_shim("user32.dll","RegisterRawInputDevices",s_register_raw);
  register_shim("user32.dll","GetRegisteredRawInputDevices",s_get_registered);
  register_shim("user32.dll","GetRawInputDeviceList",s_get_device_list);
  register_shim("user32.dll","GetRawInputDeviceInfoW",s_get_device_info);
  register_shim("user32.dll","GetRawInputData",s_get_raw_data);
  register_shim("user32.dll","RegisterDeviceNotificationW",s_register_notification);
  register_shim("user32.dll","UnregisterDeviceNotification",s_unregister_notification);
}
} // namespace dmc5rt
