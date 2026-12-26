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
    # ---- gyro SET ----
    for ins in movz_movk("x4", d(GY_OFF)): A(f"  {ins}")
    A("  mov w5, #1")                                  # abi_version
    A("  str w5, [x4]")
    A("  mov w5, #1")                                  # cmd SET
    A("  str w5, [x4, #4]")
    A(f"  mov w5, #{GAME_PID}")
    A("  str w5, [x4, #8]")
    A("  mov w5, #0x20000")
    A("  str w5, [x4, #16]")                           # x_bits
    A("  mov w5, #0x10000")
    A("  str w5, [x4, #20]")                           # y_bits
    A("  mov w8, #29")                                 # __NR_ioctl
    A("  mov w0, w10")
    for ins in movz_movk("w1", GYRO_IOCTL): A(f"  {ins}")
    A("  svc #0")
    # ---- gyro ENABLE ----
    A("  mov w5, #2")
    A("  str w5, [x4, #4]")
    A("  mov w8, #29")
    A("  mov w0, w10")
    for ins in movz_movk("w1", GYRO_IOCTL): A(f"  {ins}")
    A("  svc #0")
    # ---- sleep 6s ----
    for ins in movz_movk("x5", d(TS_OFF)): A(f"  {ins}")
    A("  mov w6, #6")
    A("  str w6, [x5]")
    A("  str wzr, [x5, #8]")
    A("  mov w8, #135")                                # __NR_nanosleep
    A("  mov x0, x5")
    A("  mov x1, xzr")
    A("  svc #0")
    # ---- gyro QUERY ----
    A("  mov w5, #5")
    A("  str w5, [x4, #4]")
    A("  mov w8, #29")
    A("  mov w0, w10")
    for ins in movz_movk("w1", GYRO_IOCTL): A(f"  {ins}")
    A("  svc #0")
    # ---- gyro DISABLE, REMOVE ----
    A("  mov w5, #3")
    A("  str w5, [x4, #4]")
    A("  mov w8, #29")
    A("  mov w0, w10")
    for ins in movz_movk("w1", GYRO_IOCTL): A(f"  {ins}")
    A("  svc #0")
    A("  mov w5, #4")
    A("  str w5, [x4, #4]")
    A("  mov w8, #29")
    A("  mov w0, w10")
    for ins in movz_movk("w1", GYRO_IOCTL): A(f"  {ins}")
    A("  svc #0")
    # ---- dump gyro_req to file ----
    for ins in movz_movk("x5", d(PATH_OFF)): A(f"  {ins}")
    A("  mov w8, #56")                                 # __NR_openat
    A("  mov w0, #-100")                               # AT_FDCWD
    A("  mov x1, x5")
    A("  mov w2, #0x241")                              # O_WRONLY|O_CREAT|O_TRUNC
    A("  mov w3, #0x1A4")                              # 0644
    A("  svc #0")
    A("  mov w11, w0")
    A("  mov w8, #64")                                 # __NR_write
    A("  mov w0, w11")
    A("  mov x1, x4")
    A("  mov w2, #160")
    A("  svc #0")
    A("  mov w8, #93")                                 # __NR_close
    A("  mov w0, w11")
    A("  svc #0")
    # ---- HWB SET ----
    for ins in movz_movk("x5", d(SET_OFF)): A(f"  {ins}")
    A(f"  mov w6, #{GAME_PID}")
    A("  str w6, [x5]")                                # target_tid
    A("  mov w6, #2")
    A("  str w6, [x5, #4]")                            # point_count
    A("  str wzr, [x5, #8]")                           # reserved
    A("  mov w6, #4")                                  # points[0].type X
    A("  str w6, [x5, #12]")
    A("  mov w6, #8")                                  # points[0].len
    A("  str w6, [x5, #16]")
    for ins in movz_movk("x7", EXEC_ADDR): A(f"  {ins}")
    A("  str x7, [x5, #20]")
    A("  mov w6, #2")                                  # points[1].type W
    A("  str w6, [x5, #28]")
    A("  mov w6, #8")
    A("  str w6, [x5, #32]")
    for ins in movz_movk("x7", WRITE_ADDR): A(f"  {ins}")
    A("  str x7, [x5, #36]")
    A("  mov w8, #29")
    A("  mov w0, w10")
    for ins in movz_movk("w1", HWB_SET_IOCTL): A(f"  {ins}")
    A("  svc #0")
    # ---- sleep 6s ----
    for ins in movz_movk("x5", d(TS_OFF)): A(f"  {ins}")
    A("  mov w6, #6")
    A("  str w6, [x5]")
    A("  str wzr, [x5, #8]")
    A("  mov w8, #135")
    A("  mov x0, x5")
    A("  mov x1, xzr")
    A("  svc #0")
    # ---- HWB READ ----
    for ins in movz_movk("x6", d(RD_OFF)): A(f"  {ins}")
    for ins in movz_movk("x7", d(BUF_OFF)): A(f"  {ins}")
    A("  mov x0, x7")                                   # buf
    A("  mov w1, #4096")                               # buf_size
    A("  str x0, [x6]")
    A("  str x1, [x6, #8]")
    A("  str wzr, [x6, #16]")                          # out_size
    A("  mov w8, #29")
    A("  mov w0, w10")
    for ins in movz_movk("w1", HWB_READ_IOCTL): A(f"  {ins}")
    A("  mov x2, x6")
    A("  svc #0")
    # ---- dump read buffer ----
    for ins in movz_movk("x5", d(PATH_OFF)): A(f"  {ins}")
    A("  mov w8, #56")
    A("  mov w0, #-100")
    A("  mov x1, x5")
    A("  mov w2, #0x241")
    A("  mov w3, #0x1A4")
    A("  svc #0")
    A("  mov w11, w0")
    A("  mov w8, #64")
    A("  mov w0, w11")
    A("  mov x1, x7")
    A("  mov w2, #4096")
    A("  svc #0")
    A("  mov w8, #93")
    A("  mov w0, w11")
    A("  svc #0")
    # ---- HWB CLEAR + exit ----
    A("  mov w8, #29")
    A("  mov w0, w10")
    for ins in movz_movk("w1", HWB_CLEAR_IOCTL): A(f"  {ins}")
    A("  svc #0")
    A("  mov w0, #0")
    A("  svc #0")                                      # exit(0)
    return c

c1 = build(0x1000)
enc1, _ = md.asm("\n".join(c1))
text_size = len(enc1)
DATA_BASE = 0x200 + ((text_size + 7) // 8) * 8
c2 = build(DATA_BASE)
enc2, _ = md.asm("\n".join(c2))
assert len(enc2) == text_size, (len(enc2), text_size)

data = bytearray(4596 + 64)
data[FD_OFF:FD_OFF+4] = struct.pack("<i", -1)
gy = struct.pack("<10I", 1, 1, GAME_PID, 0, 0x20000, 0x10000, 0, 0, 0, 0) + b"\x00" * 120
data[GY_OFF:GY_OFF+160] = gy
path = b"/data/local/tmp/rt_gyro.bin\x00"
data[PATH_OFF:PATH_OFF+len(path)] = path
ts = struct.pack("<2i", 6, 0)
data[TS_OFF:TS_OFF+16] = ts

TEXT_BASE = 0x200
off_text = TEXT_BASE
off_data = DATA_BASE
total = off_data + len(data)
total = (total + 0xFFF) & ~0xFFF

e_ident = b"\x7fELF" + bytes([2, 1, 1, 0]) + b"\x00" * 8
ehdr = e_ident + struct.pack("<HHIQQQIHHHHHH", 2, 183, 1,
                             TEXT_BASE, 64, 0, 0,
                             64, 56, 1, 0, 0, 0)
phdr = struct.pack("<IIQQQQQQ", 1, 5, 0, 0, 0, total, total, 0x1000)

img = bytearray(total)
img[0:64] = ehdr
img[64:120] = phdr
img[off_text:off_text+len(enc2)] = enc2
img[off_data:off_data+len(data)] = data

out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/rt_harness.bin"
open(out, "wb").write(img)
print(f"text={text_size} data_base={hex(DATA_BASE)} total={hex(total)} -> {out}")
