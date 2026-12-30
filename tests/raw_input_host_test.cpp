#include "dmc5rt/guest.h"
#include "dmc5rt/input.h"
#include "dmc5rt/raw_input.h"
#include "dmc5rt/win32_shim.h"
#include "dmc5rt/window.h"
#include <cassert>
#include <cstdio>

using namespace dmc5rt;
static void arg(GuestCtx& c,uint64_t offset,uint64_t value) {
  assert(guest_write(c,c.gpr[RSP]+offset,value));
}
static uint64_t call_peek(GuestCtx& c,uint64_t msg) {
  c.gpr[RCX]=msg;c.gpr[RDX]=0;c.gpr[8]=0;c.gpr[9]=0;
  c.gpr[RSP]=0x5000;arg(c,0x28,PM_REMOVE);
  auto fn=find_shim("user32.dll","PeekMessageW");assert(fn);fn(c);
  return c.gpr[RAX];
}
int main() {
  GuestCtx c;assert(guest_init(c,1<<16));
  register_win32_shims();reset_virtual_windows_for_test();reset_raw_input_for_test();

  // RAWINPUTDEVICE is 16 bytes on Win64: usage page, usage, flags, target.
  assert(guest_write(c,0x1000,uint16_t{1}));
  assert(guest_write(c,0x1002,uint16_t{6}));
  assert(guest_write(c,0x1004,uint32_t{RIDEV_DEVNOTIFY}));
  assert(guest_write(c,0x1008,uint64_t{0}));
  assert(guest_write(c,0x1010,uint16_t{1}));
  assert(guest_write(c,0x1012,uint16_t{2}));
  assert(guest_write(c,0x1014,uint32_t{RIDEV_DEVNOTIFY}));
  assert(guest_write(c,0x1018,uint64_t{0}));
  auto reg=find_shim("user32.dll","RegisterRawInputDevices");assert(reg);
  c.gpr[RCX]=0x1000;c.gpr[RDX]=2;c.gpr[8]=16;reg(c);assert(c.gpr[RAX]==1);

  // Registered-device query returns both registrations.
  auto registered=find_shim("user32.dll","GetRegisteredRawInputDevices");assert(registered);
  assert(guest_write(c,0x2000,uint32_t{0}));
  c.gpr[RCX]=0;c.gpr[RDX]=0x2000;c.gpr[8]=16;registered(c);
  assert(c.gpr[RAX]==2);
  uint32_t count=0;assert(guest_read(c,0x2000,count)&&count==2);
  c.gpr[RCX]=0x2100;c.gpr[RDX]=0x2000;c.gpr[8]=16;registered(c);
  assert(c.gpr[RAX]==2);
  uint16_t usage=0;assert(guest_read(c,0x2102,usage)&&usage==6);

  // Device-list query and fill use Win64 RAWINPUTDEVICELIST entries (16 bytes).
  auto list=find_shim("user32.dll","GetRawInputDeviceList");assert(list);
  assert(guest_write(c,0x2200,uint32_t{0}));
  c.gpr[RCX]=0;c.gpr[RDX]=0x2200;c.gpr[8]=16;list(c);
  assert(c.gpr[RAX]==3);  // mouse + keyboard + virtual gamepad
  c.gpr[RCX]=0x2300;c.gpr[RDX]=0x2200;c.gpr[8]=16;list(c);
  assert(c.gpr[RAX]==3);
  uint64_t mouse=0;assert(guest_read(c,0x2300,mouse)&&mouse==0x71000002ull);

  // RIDEV_DEVNOTIFY reports device removal/arrival and updates enumeration.
  assert(raw_input_set_device_present(RIM_TYPEMOUSE,false));
  assert(call_peek(c,0x3000)==1);
  uint32_t change_message=0;
  uint64_t change=0, changed_device=0;
  assert(guest_read(c,0x3008,change_message)&&change_message==WM_INPUT_DEVICE_CHANGE);
  assert(guest_read(c,0x3010,change)&&change==GIDC_REMOVAL);
  assert(guest_read(c,0x3018,changed_device)&&changed_device==mouse);
  assert(guest_write(c,0x2200,uint32_t{0}));
  c.gpr[RCX]=0;c.gpr[RDX]=0x2200;c.gpr[8]=16;list(c);
  assert(c.gpr[RAX]==2);
  assert(raw_input_set_device_present(RIM_TYPEMOUSE,true));
  assert(call_peek(c,0x3000)==1);
  assert(guest_read(c,0x3008,change_message)&&change_message==WM_INPUT_DEVICE_CHANGE);
  assert(guest_read(c,0x3010,change)&&change==GIDC_ARRIVAL);
  assert(guest_read(c,0x3018,changed_device)&&changed_device==mouse);

  // Device-info structure and UTF-16 device name.
  auto info=find_shim("user32.dll","GetRawInputDeviceInfoW");assert(info);
  assert(guest_write(c,0x2400,uint32_t{32}));
  assert(guest_write(c,0x2500,uint32_t{32}));
  c.gpr[RCX]=0x71000001ull;c.gpr[RDX]=RIDI_DEVICEINFO;
  c.gpr[8]=0x2400;c.gpr[9]=0x2500;info(c);
  assert(c.gpr[RAX]==32);
  uint32_t type=0,keys=0;
  assert(guest_read(c,0x2404,type)&&type==RIM_TYPEKEYBOARD);
  assert(guest_read(c,0x241c,keys)&&keys==104);
  assert(guest_write(c,0x2600,uint32_t{0}));
  c.gpr[RCX]=0x71000001ull;c.gpr[RDX]=RIDI_DEVICENAME;
  c.gpr[8]=0;c.gpr[9]=0x2600;info(c);
  uint32_t name_chars=0;assert(guest_read(c,0x2600,name_chars)&&name_chars>4);

  // Key injection produces ordinary key messages and WM_INPUT with retrievable RAWINPUT.
  assert(input_post_key(0,0x41,true,2));
  assert(call_peek(c,0x3000)==1);
  uint32_t message=0;assert(guest_read(c,0x3008,message)&&message==WM_KEYDOWN);
  assert(call_peek(c,0x3000)==1);
  assert(guest_read(c,0x3008,message)&&message==WM_INPUT);
  uint64_t raw_handle=0;assert(guest_read(c,0x3018,raw_handle)&&raw_handle!=0);
  auto get=find_shim("user32.dll","GetRawInputData");assert(get);
  assert(guest_write(c,0x4000,uint32_t{0}));
  c.gpr[RSP]=0x5000;arg(c,0x28,24);
  c.gpr[RCX]=raw_handle;c.gpr[RDX]=RID_INPUT;c.gpr[8]=0;c.gpr[9]=0x4000;get(c);
  assert(c.gpr[RAX]==0);
  uint32_t raw_size=0;assert(guest_read(c,0x4000,raw_size)&&raw_size==40);
  c.gpr[RSP]=0x5000;arg(c,0x28,24);
  c.gpr[RCX]=raw_handle;c.gpr[RDX]=RID_INPUT;c.gpr[8]=0x4100;c.gpr[9]=0x4000;get(c);
  assert(c.gpr[RAX]==40);
  assert(guest_read(c,0x4100,type)&&type==RIM_TYPEKEYBOARD);
  uint16_t raw_vk=0;assert(guest_read(c,0x4100+30,raw_vk)&&raw_vk==0x41);

  // Mouse movement emits a RAWINPUT mouse record.
  assert(input_post_pointer(0,12,34,1));
  assert(call_peek(c,0x3000)==1); // legacy WM_MOUSEMOVE
  assert(call_peek(c,0x3000)==1); // WM_INPUT
  assert(guest_read(c,0x3008,message)&&message==WM_INPUT);
  assert(guest_read(c,0x3018,raw_handle)&&raw_handle!=0);
  assert(guest_write(c,0x4000,uint32_t{48}));
  c.gpr[RSP]=0x5000;arg(c,0x28,24);
  c.gpr[RCX]=raw_handle;c.gpr[RDX]=RID_INPUT;c.gpr[8]=0x4100;c.gpr[9]=0x4000;get(c);
  int32_t raw_x=0,raw_y=0;
  assert(guest_read(c,0x4100+36,raw_x)&&raw_x==12);
  assert(guest_read(c,0x4100+40,raw_y)&&raw_y==34);

  // Device notification handles are opaque and unregisterable.
  assert(guest_write(c,0x4800,uint32_t{12}));
  assert(guest_write(c,0x4804,uint32_t{5}));
  c.gpr[RCX]=0;c.gpr[RDX]=0x4800;c.gpr[8]=0;
  auto notify=find_shim("user32.dll","RegisterDeviceNotificationW");assert(notify);notify(c);
  const uint64_t notification=c.gpr[RAX];assert(notification!=0);
  auto unnotify=find_shim("user32.dll","UnregisterDeviceNotification");assert(unnotify);
  c.gpr[RCX]=notification;unnotify(c);assert(c.gpr[RAX]==1);

  // Virtual HID gamepad: present by default (touch pad always
  // exists); removal/arrival transitions notify and re-enumerate.
  assert(guest_write(c,0x2200,uint32_t{0}));
  c.gpr[RCX]=0;c.gpr[RDX]=0x2200;c.gpr[8]=16;list(c);
  assert(c.gpr[RAX]==3);
  assert(!raw_input_set_device_present(99,true));
  assert(raw_input_set_device_present(RIM_TYPEHID,false));
  assert(raw_input_set_device_present(RIM_TYPEHID,true));
  assert(!raw_input_set_device_present(RIM_TYPEHID,true));  // no transition
  assert(guest_write(c,0x2200,uint32_t{0}));
  c.gpr[RCX]=0;c.gpr[RDX]=0x2200;c.gpr[8]=16;list(c);
  assert(c.gpr[RAX]==3);
  assert(guest_write(c,0x2400,uint32_t{32}));
  assert(guest_write(c,0x2500,uint32_t{32}));
  c.gpr[RCX]=0x71000003ull;c.gpr[RDX]=RIDI_DEVICEINFO;
  c.gpr[8]=0x2400;c.gpr[9]=0x2500;info(c);
  assert(c.gpr[RAX]==32);
  assert(guest_read(c,0x2404,type)&&type==RIM_TYPEHID);
  uint16_t page=0;assert(guest_read(c,0x2414,page)&&page==1);
  assert(guest_read(c,0x2416,usage)&&usage==5);
  assert(raw_input_set_device_present(RIM_TYPEHID,false));
  assert(guest_write(c,0x2200,uint32_t{0}));
  c.gpr[RCX]=0;c.gpr[RDX]=0x2200;c.gpr[8]=16;list(c);
  assert(c.gpr[RAX]==2);

  guest_shutdown(c);
  std::puts("[raw-input-host-test] registration, device enumeration/info, WM_INPUT and GetRawInputData OK");
  return 0;
}
