# 鸿蒙 PC 内核能力探测

**目的**：在改 iDroid 之前，先搞清楚鸿蒙 PC 的内核（HongMeng Kernel 1.13.0）
到底支持哪些 iDroid 依赖的 syscall 和 CPU 特性。这是一个独立的、不依赖
iDroid 工程的小 C++ 程序。

## 这个 probe 测什么

| 类别 | 测试项 | 为什么重要 |
|---|---|---|
| OS | `uname` / `/proc/sys/kernel/ostype` | 确认跑在鸿蒙 PC 上 |
| CPU | `/proc/cpuinfo` / `AT_HWCAP` | PAC / JSCVT / LRCPC 硬件特性 |
| prctl | `PR_PAC_SET_ENABLED_KEYS = 60` | iDroid 用 prctl(60, 0xf) 关 PAC key 的关键调用 |
| prctl | `PR_SET_NO_NEW_PRIVS` | seccomp 的前置 |
| prctl | `PR_GET_SECCOMP` | seccomp 状态 |
| syscall | `process_vm_readv` | ikernel 内部用 |
| syscall | `seccomp(SECCOMP_SET_MODE_STRICT)` | 看 seccomp 在内核里是否实现 |
| syscall | `pidfd_getfd` | ikernel 5.6+ 依赖 |
| syscall | `mmap` at 0x100000000 / 0x180000000 | guest 地址空间能不能 map |
| PAC 指令 | `pacia` / `autia` 在 keys 默认态 | PAC 指令在鸿蒙 PC 上是否真跑 |
| PAC 指令 | `pacia` / `autia` 在 keys 关掉后 | 验证 prctl 关 key 是否真的生效 |

## 编译

在能交叉编译 aarch64 static 二进制的 Linux 或 macOS 上：

### 用 NDK（Android）

```sh
$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang++ \
    -static -O2 -o probe probe.cpp
# macOS:
$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android33-clang++ \
    -static -O2 -o probe probe.cpp
```

### 用 aarch64-linux-gnu 工具链（Linux）

```sh
aarch64-linux-gnu-g++ -static -O2 -o probe probe.cpp
```

编出来的 `probe` 是一个 static aarch64 ELF，没有动态链接依赖。

## 推到鸿蒙 PC 跑

### 用 hdc（推荐）

如果你已经有鸿蒙 PC 的 hdc 连接：

```sh
hdc file send probe /data/local/tmp/probe
hdc shell "chmod 755 /data/local/tmp/probe"
hdc shell "/data/local/tmp/probe"
```

### 不用 hdc

任何能把二进制丢进鸿蒙 PC 并执行的办法都行，比如：
- 在鸿蒙 PC 上跑一个 SSH 服务器，scp 上去
- 用华为分享、U盘拷贝，然后在鸿蒙 PC 的终端里执行

## 预期输出

正常 Linux 5.13+ 内核上，你会看到：

```
=== prctl ===
  prctl(PR_PAC_SET_ENABLED_KEYS(query)=60, 0x0) = 0
  prctl(PR_PAC_SET_ENABLED_KEYS(all off)=60, 0xf) = 0
  prctl(PR_PAC_SET_ENABLED_KEYS(none)=60, 0x0) = 0
  prctl(PR_SET_NO_NEW_PRIVS=38, 0x1) = 0

=== PAC instruction behaviour ===
  pacia (unsigned pointer, keys default): ok, result = 0x...  (signed)
  autia (unsigned pointer, keys default): SIGILL/SIGSEGV (likely keys on)
  -- now disabling keys via prctl --
  pacia (keys off): ok, result = 0x1234567890abcdef (should equal input)
  autia (keys off): ok, result = 0x1234567890abcdef
```

鸿蒙 PC 上我们**预期**会看到：

```
=== prctl ===
  prctl(PR_PAC_SET_ENABLED_KEYS(query)=60, 0x0) = -1  errno=22 (EINVAL)
  prctl(PR_PAC_SET_ENABLED_KEYS(all off)=60, 0xf) = -1  errno=22 (EINVAL)
  ...
```

如果是这样，那就**确认了** `docs/ohos-pac-fix.md` 的根因判断，需要走完整
修复方案。

如果 prctl 居然**返回 0**（很意外但有可能），那说明鸿蒙 PC 实际上有
这个 prctl，只是 Setup.java 里的探测路径有问题，那就要重新看 App 端。

## 怎么用这个 probe 的结果

把完整输出贴到一个 issue 或者写进 `findings.md`：

1. 看 `prctl` 那一段：EINVAL = 走完整修复方案；0 = 重新调查 App 端。
2. 看 `mmap` 那一段：如果 guest 地址段 map 不上，ikernel 根本起不来，
   这是更大的问题。
3. 看 `seccomp`：如果 seccomp 没实现，ikernel 也没法工作，问题严重。
4. 看 `PAC instruction behaviour`：确认鸿蒙 PC 的 PAC 硬件行为是不是
   跟标准 Linux 一致。

## 注意

- 这个 probe 是**只读**的，不写任何系统状态。
- `prctl(PR_SET_NO_NEW_PRIVS, 1)` 一旦设了不能撤销，但这只影响 probe 进程
  自己，probe 退出就没了。
- probe 会尝试 `mmap` 两段固定地址，但**马上 munmap**，不影响系统。
- PAC 指令的测试用 `sigsetjmp`/`siglongjmp` 保护，即使 SIGILL 也不会让
  probe 进程崩。
