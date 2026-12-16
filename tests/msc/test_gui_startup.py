"""Run the built ARM GUI initialization and first splash/USB draws in Unicorn.

Usage: python test_gui_startup.py build/sd2psx.elf
Requires unicorn and pyelftools. Hardware, settings, and RP2040 ROM helpers are
stubbed; LVGL, its allocator, and rendering execute from the actual ELF.
This catches GUI heap exhaustion, not physical device startup failures.
"""
import sys,struct
from collections import deque
from elftools.elf.elffile import ELFFile
from unicorn import Uc,UC_ARCH_ARM,UC_MODE_THUMB,UC_MODE_MCLASS,UC_HOOK_CODE
from unicorn.arm_const import *
f=ELFFile(open(sys.argv[1],'rb')); syms={s.name:s['st_value']&~1 for s in f.get_section_by_name('.symtab').iter_symbols() if s['st_value']}
u=Uc(UC_ARCH_ARM,UC_MODE_THUMB|UC_MODE_MCLASS)
u.mem_map(0x10000000,0x1000000);u.mem_map(0x20000000,0x50000);u.mem_map(0x30000000,0x1000)
for s in f.iter_segments():
 if s['p_type']=='PT_LOAD' and s['p_filesz']:u.mem_write(s['p_vaddr'],s.data())
u.reg_write(UC_ARM_REG_SP,0x20042000-16);u.reg_write(UC_ARM_REG_LR,0x30000001)
R=[UC_ARM_REG_R0,UC_ARM_REG_R1,UC_ARM_REG_R2,UC_ARM_REG_R3]
def reg(i):return u.reg_read(R[i])
def ret(v=0):u.reg_write(UC_ARM_REG_R0,v&0xffffffff);u.reg_write(UC_ARM_REG_PC,u.reg_read(UC_ARM_REG_LR))
def cstr(a):
 b=bytearray()
 while a and len(b)<500:
  c=u.mem_read(a,1)[0];a+=1
  if not c:break
  b.append(c)
 return b.decode(errors='replace')
hooks={}
def put(names,fn):
 for n in names:
  if n in syms:hooks[syms[n]]=fn
put(['__wrap___clzl','__clzsi2'],lambda:ret(32-reg(0).bit_length()))
put(['__wrap___ctzsi2'],lambda:ret((reg(0)&-reg(0)).bit_length()-1 if reg(0) else 32))
def signed_div():
 a,b=reg(0),reg(1)
 a=a if a<2**31 else a-2**32;b=b if b<2**31 else b-2**32
 q=int(a/b);u.reg_write(UC_ARM_REG_R1,(a-q*b)&0xffffffff);ret(q)
put(['__wrap___aeabi_idiv'],signed_div)
put(['oled_init','oled_is_powered_on'],lambda:ret(1))
put(['__wrap_puts', 'puts', 'oled_show','input_flip','splash_init','buffered_printf','oled_update_last_action_time',
     'keystore_init'],lambda:ret())
frame = bytearray(128 * 64)
def write_pixels():
    x, y, width, height = (reg(i) for i in range(4))
    source = struct.unpack('<I', u.mem_read(u.reg_read(UC_ARM_REG_SP), 4))[0]
    assert width * height <= 128 * 8
    assert x + width <= 128 and y + height <= 64
    pixels = u.mem_read(source, width * height)
    for row in range(height):
        offset = (y + row) * 128 + x
        frame[offset:offset + width] = bytes(bool(p) for p in pixels[row * width:(row + 1) * width])
    ret()
put(['oled_write_pixels'], write_pixels)
mock_time_us = 1
def time_return():
 u.reg_write(UC_ARM_REG_R1, mock_time_us >> 32)
 ret(mock_time_us)
put(['time_us_64','get_absolute_time'],time_return)
for n in syms:
 if n.startswith('settings_get_'):put([n],lambda:ret(0))
for n in ('settings_get_mode', 'settings_get_usb_mode', 'settings_get_mca_enabled'):
    hooks.pop(syms[n], None)
put(['multicore_lockout_victim_is_initialized', 'wear_leveling_write', 'settings_serialize'], lambda:ret())
put(['settings_get_ps2_cardsize'],lambda:ret(8))
sd_present = False
put(['sd_is_initialized'], lambda: ret(sd_present))
def read_cid():
    cid = bytearray(16)
    if sd_present:
        cid[4:7] = b'\x1bAB'
        cid[13:16] = bytes([6, 24, 1])
    u.mem_write(reg(0), bytes(cid))
    ret(reg(0))
put(['sd_get_CID'], read_cid)
put(['__wrap_memset','memset'],lambda:(u.mem_write(reg(0),bytes([reg(1)&255])*reg(2)),ret(reg(0))))
put(['__wrap_memcpy','memcpy','__wrap___aeabi_memcpy'],lambda:(u.mem_write(reg(0),bytes(u.mem_read(reg(1),reg(2)))),ret(reg(0))))
put(['__wrap___aeabi_uidiv','__aeabi_uidiv'],lambda:ret(reg(0)//reg(1)))
def divmod_hook():
 a,b=reg(0),reg(1)
 u.reg_write(UC_ARM_REG_R1,a%b);ret(a//b)
put(['__wrap___aeabi_uidivmod','__aeabi_uidivmod'],divmod_hook)
def divmod64_hook():
    dividend = reg(0) | (reg(1) << 32)
    divisor = reg(2) | (reg(3) << 32)
    quotient, remainder = divmod(dividend, divisor)
    u.reg_write(UC_ARM_REG_R1, quotient >> 32)
    u.reg_write(UC_ARM_REG_R2, remainder & 0xffffffff)
    u.reg_write(UC_ARM_REG_R3, remainder >> 32)
    ret(quotient)
put(['__wrap___aeabi_uldivmod', '__aeabi_uldivmod'], divmod64_hook)
def log():
    fmt = struct.unpack('<I', u.mem_read(u.reg_read(UC_ARM_REG_SP), 4))[0]
    print('LVGL:', cstr(reg(3)), cstr(fmt), flush=True)
    ret()
put(['_lv_log_add'], log)
trace = deque(maxlen=20)
last = None
repeat = 0
returned = False
rev = {v:k for k,v in syms.items()}
def step(uc, address, size, data):
    global last, repeat, returned
    if address == 0x30000000:
        returned = True
        u.emu_stop()
        return
    if address in hooks:
        hooks[address]()
        return
    if address in rev:
        trace.append(rev[address])
    repeat = repeat + 1 if address == last else 0
    last = address
    if repeat > 100:
        raise AssertionError(f'Firmware halted at {address:#x}: {list(trace)}')
u.hook_add(UC_HOOK_CODE, step)
def call(name, *args):
    global returned
    returned = False
    for i, value in enumerate(args[:4]):
        u.reg_write(R[i], value)
    if len(args) > 4:
        u.mem_write(u.reg_read(UC_ARM_REG_SP), struct.pack(f'<{len(args) - 4}I', *args[4:]))
    u.reg_write(UC_ARM_REG_LR, 0x30000001)
    u.emu_start(syms[name] | 1, 0, count=90000000)
    assert returned, f'{name} did not return: {list(trace)}'
    return reg(0)
def heap(label):
    call('lv_mem_monitor', 0x20044000)
    values = struct.unpack('<6I2B', u.mem_read(0x20044000, 26))
    print(f'{label}: free={values[2]} largest={values[3]} bytes', flush=True)

call('gui_init')
heap('GUI initialized')
widget = struct.unpack('<I', u.mem_read(syms['splash_image'], 4))[0]
source = call('lv_img_get_src', widget)
screen = call('lv_obj_get_screen', widget)
pixels = bytes(u.mem_read(syms['splash_img'], 1032))
call('lv_tick_inc', 1000)
call('lv_timer_handler')
heap('Splash rendered')
# Select through real LVGL event handlers, including reselecting PS3 MCA.
def object_ptr(name):
    return struct.unpack('<I', u.mem_read(syms[name], 4))[0]

def label_text(name):
    return cstr(call('lv_label_get_text', object_ptr(name)))

def label_rows(obj):
    if call('lv_obj_check_type', obj, syms['lv_label_class']):
        yield cstr(call('lv_label_get_text', obj)).lstrip('> '), call('lv_obj_get_parent', obj)
    count = call('lv_obj_get_child_cnt', obj)
    for index in range(count):
        yield from label_rows(call('lv_obj_get_child', obj, index))

click = 7  # LV_EVENT_CLICKED
menu_screen = object_ptr('scr_menu')
info_row = dict(label_rows(object_ptr('main_page')))['Info']
usb_row = call('lv_obj_get_parent', object_ptr('lbl_usb_mode'))
boot_row = call('lv_obj_get_parent', object_ptr('lbl_mode'))
call('lv_disp_load_scr', menu_screen)
call('lv_event_send', info_row, click, 0)
assert label_text('lbl_sd_mid') == 'N/A'
sd_present = True
call('gui_menu_reset')
call('lv_event_send', info_row, click, 0)
assert label_text('lbl_sd_mid') == '001B'
assert label_text('lbl_sd_oid') == '4142'
assert label_text('lbl_sd_date') == '06/2024'

# The Boot Mode value is saved mode, while USB Mode shows the current profile.
call('gui_menu_reset')
call('lv_event_send', boot_row, click, 0)
call('lv_event_send', dict(label_rows(object_ptr('option_page')))['PS2'], click, 0)
assert label_text('lbl_mode') == 'PS2'
call('gui_menu_collect')
call('settings_set_mode', 2)  # MODE_TEMP_PS1
call('gui_request_refresh')
assert call('settings_get_mode', 1) == 0 and label_text('lbl_mode') == 'PS2'
call('settings_set_mode', 0)
call('gui_init')   # A new session reuses the GUI.
assert label_text('lbl_mode') == 'PS1' and label_text('lbl_usb_mode') == 'Normal'

# DevLink is a USB mode like PS3; the Boot Mode stays the console bus.
usb_modes = {'Normal': 0, 'PS3': 1, 'DevLink': 3}
sequence = ['Normal', 'PS3', 'PS3', 'Normal']
devlink = 'gui_devlink_status' in syms
if devlink:
    sequence += ['DevLink', 'PS3', 'DevLink', 'Normal']
sequence.append('PS3')
for name in sequence:
    call('lv_event_send', usb_row, click, 0)
    choices = dict(label_rows(object_ptr('option_page')))
    assert ('DevLink' in choices) == devlink
    call('lv_event_send', choices[name], click, 0)
    assert bool(call('settings_get_mca_enabled')) == (name == 'PS3')
    assert call('settings_get_usb_mode', 1) == usb_modes[name]
    assert label_text('lbl_usb_mode') == name and label_text('lbl_mode') == 'PS1'
    call('gui_menu_collect')
call('lv_event_send', usb_row, click, 0)
call('lv_event_send', dict(label_rows(object_ptr('option_page')))['Mass'], click, 0)
assert call('settings_get_usb_mode', 1) == 2
assert call('settings_get_usb_mode', 0) == 1
assert call('settings_get_mca_enabled')
assert label_text('lbl_usb_mode') == 'Mass'
heap('USB icon rendered')
assert call('lv_disp_get_scr_act', 0) == screen
assert call('lv_img_get_src', widget) == source
usb_pixels = bytes(u.mem_read(syms['splash_img'], 1032))
assert usb_pixels != pixels
assert frame == bytes((p >> bit) & 1 for p in usb_pixels[8:] for bit in range(7, -1, -1))
call('settings_set_usb_mode', call('settings_get_usb_mode', 0))
call('gui_usb_storage', 0)
assert label_text('lbl_usb_mode') == 'PS3'
# Normal GUI refresh reloads the card image into the same buffer after remount.
def read_card_image():
    u.mem_write(reg(0), pixels)
    ret(1)
put(['card_config_read_image'], read_card_image)
call('splash_update_current', 0, 0, 1)
assert bytes(u.mem_read(syms['splash_img'], 1032)) == pixels
assert call('lv_img_get_src', widget) == source
call('lv_refr_now', 0)
heap('Normal screen restored')
call('settings_set_usb_mode', 2)
call('gui_usb_storage', 1)
assert call('lv_disp_get_scr_act', 0) == screen
call('settings_set_usb_mode', call('settings_get_usb_mode', 0))
call('gui_usb_storage', 0)
call('splash_update_current', 0, 0, 1)
assert call('lv_img_get_src', widget) == source
assert bytes(u.mem_read(syms['splash_img'], 1032)) == pixels
print('GUI startup, live mode labels, late SD info, USB selection and image restoration passed')

if 'gui_mx4sio' in syms:
    hooks.pop(syms['settings_get_mx4sio'], None)
    flash = bytearray(512)

    def flash_read():
        offset, dest, length = (reg(i) for i in range(3))
        u.mem_write(dest, bytes(flash[offset:offset + length]))
        ret(1)

    def flash_write():
        offset, source, length = (reg(i) for i in range(3))
        flash[offset:offset + length] = u.mem_read(source, length)
        ret(1)

    put(['wear_leveling_init'], lambda: ret(1))
    put(['wear_leveling_read'], flash_read)
    put(['wear_leveling_write'], flash_write)
    call('settings_init')
    assert not call('settings_get_mx4sio')
    call('settings_set_mode', 1)
    call('lv_disp_load_scr', menu_screen)
    call('gui_menu_reset')
    call('lv_event_send', boot_row, click, 0)
    call('lv_event_send', dict(label_rows(object_ptr('option_page')))['MX4SIO'], click, 0)
    call('gui_menu_collect')
    assert not call('settings_get_mx4sio')  # Just opening the confirmation does not switch.
    warning = object_ptr('mx4sio_warning')
    call('lv_event_send', dict(label_rows(warning))['Start'], click, 0)
    assert call('settings_get_mx4sio')
    call('settings_save_mx4sio')
    call('settings_init')
    assert call('settings_get_mx4sio') and call('settings_get_mode', 0) == 1

    sd_present = False
    sectors = 64 * 1024 * 2048
    call('gui_mx4sio_status', sectors, 0, 0, 0)
    call('gui_mx4sio', 1)
    assert call('lv_disp_get_scr_act', 0) == object_ptr('scr_mx4sio')
    call('gui_task')
    assert '64.0G' in label_text('mx4sio_size_lbl')
    active_labels = dict(label_rows(object_ptr('scr_mx4sio')))
    assert {'Read', 'Write', 'MX4SIO Mode', 'Menu'} <= active_labels.keys()
    assert call('lv_obj_has_flag', object_ptr('mx4sio_read_indicator'), 1)
    call('gui_mx4sio_status', sectors, 12 * 2048, 0, 0)
    mock_time_us += 250_000
    call('gui_task')
    assert not call('lv_obj_has_flag', object_ptr('mx4sio_read_indicator'), 1)
    assert label_text('mx4sio_read_lbl') == '12.0MB'
    mock_time_us += 250_000
    call('gui_task')
    assert call('lv_obj_has_flag', object_ptr('mx4sio_read_indicator'), 1)
    call('gui_mx4sio_status', sectors, 12 * 2048, 4 * 2048, 0)
    mock_time_us += 250_000
    call('gui_task')
    assert label_text('mx4sio_message') == 'MX4SIO Mode'
    assert label_text('mx4sio_write_lbl') == '4.0MB'
    assert not call('lv_obj_has_flag', object_ptr('mx4sio_write_indicator'), 1)
    call('gui_mx4sio_status', sectors, 12 * 2048, 4 * 2048, 2)
    mock_time_us += 250_000
    call('gui_task')
    assert call('lv_obj_has_flag', object_ptr('mx4sio_write_indicator'), 1)
    assert label_text('mx4sio_message') == 'Write errors: 2'
    call('lv_refr_now', 0)
    heap('MX4SIO screen rendered')
    group = call('lv_group_get_default')
    call('lv_group_send_data', group, 54)  # INPUT_KEY_MENU
    assert call('lv_disp_get_scr_act', 0) == object_ptr('scr_mx4sio_menu')
    call('lv_group_send_data', group, 53)  # INPUT_KEY_BACK
    assert call('lv_disp_get_scr_act', 0) == object_ptr('scr_mx4sio')
    call('lv_group_send_data', call('lv_group_get_default'), 52)  # INPUT_KEY_ENTER
    assert not call('settings_get_mx4sio')
    assert call('lv_disp_get_scr_act', 0) == object_ptr('scr_mx4sio')
    call('settings_save_mx4sio')
    sd_present = True
    call('gui_mx4sio', 0)
    assert call('lv_disp_get_scr_act', 0) == object_ptr('scr_main')
    call('settings_init')
    assert not call('settings_get_mx4sio') and call('settings_get_mode', 0) == 1
    print('MX4SIO confirmation, active screen, return, and saved boot preference passed')
