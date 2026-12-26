import struct, sys
from keystone import Ks, KS_ARCH_ARM64, KS_MODE_LITTLE_ENDIAN

md = Ks(KS_ARCH_ARM64, KS_MODE_LITTLE_ENDIAN)

GAME_PID = 6266
EXEC_ADDR = 0x751786F000   # libUE4 .text
WRITE_ADDR = 0x751fab0100  # libUE4 rwxp writable page

GYRO_IOCTL = 0xC00344A0     # _IOWR('D',48,160)
HWB_SET_IOCTL = 0x400F4514  # _IOW('D',15,276)
HWB_READ_IOCTL = 0xC0104418 # _IOWR('D',16,24)
HWB_CLEAR_IOCTL = 0x00110044 # _IO('D',17)

FD_OFF   = 0
GY_OFF   = 8
SET_OFF  = 168
RD_OFF   = 444
BUF_OFF  = 468
PATH_OFF = 4564
TS_OFF   = 4596

def movz_movk(reg, val):
    lo = val & 0xFFFF
    out = [f"movz {reg}, #{hex(lo)}"]
    for shift in (16, 32, 48):
        part = (val >> shift) & 0xFFFF
        if part:
            out.append(f"movk {reg}, #{hex(part)}, lsl #{shift}")
    return out

def build(data_base):
    c = []
    A = c.append
    d = lambda off: data_base + off
    # ---- syscall scan for control fd ----
    for ins in movz_movk("w1", 0x44464D50): A(f"  {ins}")
    for ins in movz_movk("w2", 0x504D4644): A(f"  {ins}")
    A("  mov w9, #440")
    A("  mov w10, #-1")
    A("loop:")
    A("  mov w8, w9")
    A("  mov w0, w1")
    A("  mov w1, w2")
    A("  mov w2, wzr")
    for ins in movz_movk("x3", d(FD_OFF)): A(f"  {ins}")
    A("  svc #0")
    A("  cmp w0, #0")
    A("  b.ge found_fd")
    A("  sub w9, w9, #1")
    A("  cmp w9, #-1")
    A("  b.gt loop")
    A("  mov w0, #1")
    A("  svc #0")
    A("found_fd:")
    A("  str w0, [x3]")
