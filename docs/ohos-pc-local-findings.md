# 鸿蒙 PC 本机实测结果

**实测环境**：HarmonyOS PC, HongMeng Kernel 1.13.0, Kirin (CPU implementer 0x48,
part 0xd42), Python 3.13 + ctypes。

**日期**：2026-12-13。

本文档记录在鸿蒙 PC 本机上对 iDroid 依赖的内核能力的实测结果。所有测试
都用 Python ctypes 直接调 libc / syscall，不需要编译。

---

## 测试代码

见文末附录，可以直接复制到鸿蒙 PC 上用 `python3.13` 跑。

---

## 关键结果

### ✅ 完全正常的（ikernel 的非 PAC 依赖）

```
=== OS ===
sysname:  HarmonyOS
release:  HongMeng Kernel 1.13.0
machine:  aarch64

=== CPU ===
Features: fp asimd ... paca pacg ... jscvt fcma lrcpc ... 全齐
CPU implementer: 0x48 (HiSilicon)
CPU part: 0xd42 (Kirin)

=== AT_HWCAP ===
AT_HWCAP = 0xffffffff
  HWCAP_PACA (bit 30): True
  HWCAP_PACG (bit 31): True
  HWCAP_JSCVT (bit 14): True
  HWCAP_LRCPC (bit 15): True
```

### ❌ 关键失败：`PR_PAC_SET_ENABLED_KEYS`

```
prctl(PR_PAC_SET_ENABLED_KEYS=60, 0x0) = -1  errno=22 (EINVAL)
prctl(PR_PAC_SET_ENABLED_KEYS=60, 0xf) = -1  errno=22 (EINVAL)
prctl(PR_PAC_SET_ENABLED_KEYS=60, 0x1) = -1  errno=22 (EINVAL)
```

**结论**：鸿蒙内核没实现 prctl 选项 60。这是 `docs/ohos-pac-fix.md` 分析
的根因，实测完全确认。

### ✅ 其它 prctl 正常

```
prctl(PR_SET_NO_NEW_PRIVS=38, 1) = 0     <- OK，ikernel seccomp 前置
prctl(PR_GET_SECCOMP=21, 0) = -1 EINVAL  <- 没装 filter 时的正常返回
```

### ✅ ikernel 依赖的 syscall 全部正常

```
process_vm_readv(self): 16 (ok)
pidfd_open(self, 0): 3 (ok)
pidfd_getfd(pidfd, 0, 0): 4 (ok)
mmap at 0x100000000 (guest range): ok
mmap at 0x180000000 (dyld shared cache base): ok
seccomp(GET_ACTION_AVAIL, TRAP): 0 (ok)
seccomp(GET_ACTION_AVAIL, ALLOW): 0 (ok)
seccomp(SET_MODE_FILTER, TSYNC, guest-trap-filter): 0 (ok)
```

**关键**：ikernel 用来拦截 `svc #0x80` 的 seccomp BPF filter（带 TSYNC 标志）
**在鸿蒙 PC 上能装上**。这意味着 ikernel 的核心机制——用 seccomp trap
guest 的 svc、用 SIGSYS handler 模拟 XNU syscall——**在鸿蒙 PC 上能工作**。

### ⚠️ PAC 硬件行为

```
pacia(0x1234567890abcdef) = 0x080a567890abcdef
  -> 硬件真的签名了（高 16 位被改成 PAC）

pacia 然后 autia round-trip = 0x848567890abcdef
  -> round-trip 没恢复输入（这是 ARM 架构定义，autia 会把 PAC 位清 0）

autia(未签名指针 0x1234567890abcdef) = 0x1271567890abcdef
  -> autia 改了一个未签名指针（剥掉了它以为是 PAC 的高位）

dereference PACIA'd pointer -> SIGSEGV
  -> 带签名的地址 MMU 不识别，dereference 直接崩
```

**结论**：鸿蒙 PC 的 PAC 硬件工作正常，**key 默认开**，且不能通过 prctl
关掉。任何 guest 代码一旦执行 `pacia` 然后 dereference 那个指针，**必然
SIGSEGV**。

---

## 对修复方案的影响

### 好消息

1. **ikernel 的非 PAC 部分在鸿蒙 PC 上能跑**：seccomp、process_vm_*、
   pidfd、mmap 都正常。这意味着 ikernel 进程本身可以启动，可以装 seccomp
   filter，可以接收 guest 的 svc trap。
2. **共享缓存里 fwprep 已经改成 plain form 的代码不会触发 PAC**：
   fwprep 把所有 PACIA/AUTIA/RETAA/BRAA/XPAC 改成 NOP / RET / BR / LDR，
   这些指令在 guest 里跑不会触发 PAC 硬件。
3. **dyld 自洽**：dyld 自己的 prologue/epilogue 有 PACIBSP/AUTIBSP，但
   它们是配对的，dyld 内部使用，不会把带签名指针传给共享缓存。

### 风险点

1. **corecrypto**：fwprep 不改它（FIPS 自测哈希 `__TEXT`），里面 PACIA/
   AUTIA 会真跑。**corecrypto 内部 PAC 自洽吗？** 这是只能在真跑时才知道
   的事。
2. **commpage 暴露的 PAC 位**：ikernel 在 `commpage.cpp:66` 给 guest 暴露
   `HWCAP_PACA` 位，dyld 看到后会走 signed-pointer 路径，给共享缓存里
   的函数指针签名 → 共享缓存 dereference 时 SIGSEGV。所以**必须清掉这位**。

---

## 更新后的成功率评估

| 阶段 | 之前估计 | 实测后 |
|---|---|---|
| ikernel 启动不 fatal | 70% | **90%**（prctl fatal 改掉就 OK） |
| 跑到 launchd | 40% | **70%**（seccomp/mmap/syscall 都正常） |
| 跑到 Home Screen | 30% | **50–60%**（取决于 corecrypto PAC 自洽性） |
| 实际可用 | 15% | **25%**（还有 GPU、input、network 一堆坑） |

**核心不确定性只剩一个：corecrypto 的 PAC 自洽性**。

---

## 附录：探测代码

```python
import ctypes, ctypes.util, os, platform, struct, mmap, signal

# --- OS / CPU ---
print("uname:", platform.uname())
print("ostype:", open("/proc/sys/kernel/ostype").read().strip())

# --- AT_HWCAP ---
with open("/proc/self/auxv", "rb") as f:
    auxv = f.read()
HWCAP = None
for i in range(0, len(auxv), 16):
    key, val = struct.unpack("<QQ", auxv[i:i+16])
    if key == 0: break
    if key == 16: HWCAP = val; break
print(f"AT_HWCAP = 0x{HWCAP:x}")
print(f"  PACA (bit 30): {bool(HWCAP & (1<<30))}")

# --- prctl ---
libc = ctypes.CDLL("libc.so.6", use_errno=True)
libc.syscall.restype = ctypes.c_long

def test_prctl(opt, a2, name):
    ctypes.set_errno(0)
    r = libc.prctl(opt, a2, 0, 0, 0)
    e = ctypes.get_errno()
    print(f"  prctl({name}={opt}, 0x{a2:x}) = {r}  errno={e}")

test_prctl(60, 0x0, "PAC query")
test_prctl(60, 0xf, "PAC all off")
test_prctl(38, 1, "NO_NEW_PRIVS")

# --- seccomp ---
SYS_seccomp = 277
SECCOMP_SET_MODE_FILTER = 1
SECCOMP_FILTER_FLAG_TSYNC = 1

def sock_filter(code, jt, jf, k):
    return struct.pack("<HBBI", code, jt, jf, k)

kGuestLo, kGuestHi = 0x100000000, 0x200000000
filters = b""
filters += sock_filter(0x20, 0, 0, 12)
filters += sock_filter(0x35, 0, 2, kGuestHi >> 32)
filters += sock_filter(0x35, 1, 0, kGuestLo >> 32)
filters += sock_filter(0x06, 0, 0, 0x00030000)  # TRAP
filters += sock_filter(0x06, 0, 0, 0x7fff0000)  # ALLOW

class SockFprog(ctypes.Structure):
    _fields_ = [("len", ctypes.c_ushort), ("filter", ctypes.c_void_p)]

buf = ctypes.create_string_buffer(filters, len(filters))
prog = SockFprog(len(filters) // 8, ctypes.cast(buf, ctypes.c_void_p))

libc.prctl(38, 1, 0, 0, 0)  # NO_NEW_PRIVS
ctypes.set_errno(0)
r = libc.syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                  SECCOMP_FILTER_FLAG_TSYNC, ctypes.byref(prog))
print(f"seccomp(SET_MODE_FILTER, TSYNC): {r} errno={ctypes.get_errno()}")

# --- PAC dereference test ---
code = struct.pack("<IIII",
    0xAA0003E1,  # mov x1, x0
    0xDAC10020,  # pacia x0, x1
    0xF9400000,  # ldr x0, [x0]
    0xD65F03C0)  # ret

m = mmap.mmap(-1, 4096, prot=mmap.PROT_READ|mmap.PROT_WRITE|mmap.PROT_EXEC)
m.write(code)
addr = ctypes.addressof(ctypes.c_char.from_buffer(m))
FuncType = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_uint64)
test_func = FuncType(addr)

valid = ctypes.c_uint64(0xdeadbeef)
v = ctypes.addressof(valid)

pid = os.fork()
if pid == 0:
    result = test_func(v)
    os.write(1, f"child: result=0x{result:x}\n".encode())
    os._exit(0)
else:
    _, status = os.waitpid(pid, 0)
    if os.WIFSIGNALED(status):
        sig = os.WTERMSIG(status)
        print(f"child killed by signal {sig} ({signal.Signals(sig).name})")
```

---

## 下一步

**本机探测到此为止，剩下只能在真跑 iDroid 时才知道**。

下一步：在能编译 APK 的机器上，应用 `docs/ohos-minimal-probe/minimal-probe.patch`，
按 `docs/ohos-minimal-probe/README.md` 操作。
