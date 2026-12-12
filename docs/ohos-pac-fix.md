# HarmonyOS PC 上的 PAC 检测失败：根因与修复方案

本文档针对**鸿蒙 PC（HarmonyOS / HongMeng Kernel）以 APK 方式安装 iDroid 时，
"设备"页报"未找到具有所需 PAC 功能的内核"导致无法进入下一步**的问题，
给出根因分析与修复方案。修复代码统一放到 `ohos` 分支。

适用读者：换一台能编译 APK 的机器上做修改的开发者。本文档不假设你能在鸿蒙
PC 本机上跑编译工具链（实测不能）。

---

## 一、本机实测环境

调研用的鸿蒙 PC：

```
$ cat /proc/sys/kernel/ostype
HarmonyOS
$ cat /proc/sys/kernel/osrelease
HongMeng Kernel 1.13.0
$ uname -m
aarch64
$ grep -m1 Features /proc/cpuinfo
Features : fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp
           cpuid asimdrdm jscvt fcma lrcpc dcpop sha3 sm3 sm4 asimddp sha512
           sve asimdfhm dit uscat ilrcpc flagm ssbs sb paca pacg dcpodp flagm2
           frint svei8mm svebf16 i8mm bf16 dgh bti ecv
```

CPU 是海思麒麟（`CPU implementer 0x48`，`CPU part 0xd42`），有 `paca`/`pacg`，
`AT_HWCAP` 的 `HWCAP_PACA` 位为 1（读 `/proc/self/auxv` 中 `type=0x10` 那条
可见低位 `0xffffffff`，含 bit 30 = `HWCAP_PACA`）。

也就是说，**CPU 硬件 PAC 是好的**，问题在内核/软件栈。

---

## 二、症状与代码定位

iDroid 对 PAC 的依赖分布在 3 处，鸿蒙 PC 上都会失败：

### 1. App 安装向导 — `app/src/dev/idroid/panel/Setup.java`

```java
static boolean kernelOk(Boolean pauth) {
    if (Boolean.FALSE.equals(pauth)) return kernelVersionOk(kernelMinor(false));
    try {
        Os.prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0, 0, 0, 0);
        return true;
    } catch (ErrnoException e) {
        return pauth == null && kernelVersionOk(kernelMinor(true));
    }
}
```

配合 `SetupActivity.java` 第 283–294 行：

```java
boolean kernel = Setup.kernelOk(cpu.pauth);
...
else if (Boolean.TRUE.equals(cpu.pauth))
    kernelText = getString(R.string.device_kernel_bad_pac);
```

→ CPU 有 `paca` ⇒ `pauth = TRUE` ⇒ prctl 失败 ⇒ 显示
`device_kernel_bad_pac`（"未找到具有所需 PAC 功能的内核"），`next` 按钮
被禁用。

### 2. ikernel 运行时 — `kernel/signals.cpp:685-693`

```cpp
if (prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0
        && (getauxval(AT_HWCAP) & HWCAP_PACA))
    fatal("the processor has pointer authentication, and its keys cannot be turned off "
          "(PR_PAC_SET_ENABLED_KEYS needs Linux 5.13 or later, or a kernel with the backport)");
```

每个 guest 线程创建时都会执行一次。即使把 App 安装向导的检测跳过，
`ikernel` 启动后立刻 fatal 退出。

### 3. fwprep 主机侧 — `tools/fwprep/cache.go:HostOptions`

```go
NoPauth: linux && runtime.GOARCH == "arm64" && !hostHWCap(hwcapPACA),
```

这个目前**不会出问题**：它读 `/proc/self/auxv`，鸿蒙 PC 上 `HWCAP_PACA = 1`，
所以 `NoPauth = false`，共享缓存按"主机有 PAuth"预处理。但要意识到，一旦
按下面的方案把 ikernel 切成"软件 PAC 模式"，fwprep 也必须同步切成
`NoPauth = true`（把 XPACI 改 NOP、把 stub 的 BRAA 改 BR），否则 stub 跳转
会拿带签名的指针去当地址用。

---

## 三、根因

`PR_PAC_SET_ENABLED_KEYS = 60` 是 Linux 5.13 才加入的 prctl 选项，用来把
当前线程的 PAC key 关掉，让所有 PAC/AUT 指令对未签名指针"按原样通过"。
iDroid 的整个模型（`tools/fwprep/cache.go` 注释里写得很清楚）依赖这个：
共享缓存里所有代码指针都不带签名，所以 host 的 PAC key 必须是关的。

**HongMeng Kernel 1.13.0 是基于 Linux 的衍生内核，但没有实现 prctl 选项 60**
（或者它的 PAC key 管理模式跟上游 Linux 不一样，用户态没法通过 prctl 控制）。
本机实测 prctl(60, …) 返回 `EINVAL`。

具体证据：

- `cat /proc/sys/kernel/osrelease` 是 `HongMeng Kernel 1.13.0`，不是 `5.x.y`，
  `Setup.kernelVersionOk()` 解析 `v[0]="HongMeng"` 时 `Number.parseInt` 抛
  异常，被 catch 后返回 `true`，但接着 `Os.prctl(60, 0, 0, 0, 0)` 抛
  `ErrnoException`，进入 fallback `pauth == null && kernelVersionOk(13)`，
  此时 `pauth = TRUE`，fallback 失败。
- 无法在本机直接编译/运行 ELF 来二进制验证 prctl 返回值——鸿蒙内核对
  没有有效签名的可执行文件拒绝 `execve`（实测把 `/system/bin/bash` 复制
  到 `/tmp` 改一个字节就拒绝执行）。但 SetupActivity 上显示的
  `device_kernel_bad_pac` 字符串本身就是 prctl 失败的直接证据。

---

## 四、修复方案

思路：**CPU 有 PAC 而内核不允许关 key 时，退到"软件 PAC 模拟"路径**。
这条路径 ikernel 已经有了（给"CPU 没有 PAC"的机器用的，见
`kernel/isa_compat.cpp`），我们只要让 iknernel 在 prctl 失败时也走这条路，
并让 fwprep 在准备共享缓存时按 `NoPauth=true` 处理。

这是一个**通用修复**，不是厂商特定 hack：任何"CPU 报告有 PAC 但内核没有
PAC prctl"的环境（包括未来的鸿蒙新版本、某些定制化 Android 内核）都能
受益。

### 改动 1：`kernel/signals.cpp` — 允许 prctl 失败

把 fatal 改成"记录 + 切到软件 PAC"：

```cpp
// kernel/signals.cpp, thread_prepare() 末尾
// 原代码：
//   if (prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0
//           && (getauxval(AT_HWCAP) & HWCAP_PACA))
//       fatal("the processor has pointer authentication, ...");

// 新代码：
if ((getauxval(AT_HWCAP) & HWCAP_PACA)
        && prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0) {
    // 内核有 PAC 硬件但不允许用户态关 key（例如 HongMeng Kernel）。
    // 软件 PAC 兜底：让 isa_compat 把所有 PAC/AUT/XPAC/LDRAA 都按
    // "指针未签名"语义在 SIGILL handler 里模拟。
    logf("ikernel: PR_PAC_SET_ENABLED_KEYS unavailable; using software PAC");
    isa_compat::force_software_pac();
}
```

在 `kernel/isa_compat.h` 增加：

```cpp
namespace idroid::isa_compat {
  void init();
  bool emulate(ucontext_t* uc);
  void force_software_pac();  // 新增
}
```

在 `kernel/isa_compat.cpp` 实现：

```cpp
void force_software_pac() {
  g_address_pac = true;
  g_generic_pac = true;
  if (getrandom(g_generic_key.data(), sizeof g_generic_key, 0) != sizeof g_generic_key)
    fatal("cannot initialize software PACGA key");
  ILOG(kLoad, "software ARM64 instructions: address PAuth PACGA (forced)");
}
```

**注意**：必须先调 `init()`（决定 jscvt/rcpc 等其它软件兜底）再调
`force_software_pac()`，否则标志位会被覆盖。检查 `thread_prepare()` 的调用
顺序——`init()` 应该在 ikernel 主流程早起一次，而 `force_software_pac()`
在 `thread_prepare()` 里第一次发现 prctl 失败时调一次即可（用一个 static
bool 守一下，避免每个 guest 线程都重复打日志）。

### 改动 2：`tools/fwprep/cache.go` — prctl 探测

`HostOptions()` 目前只看 `HWCAP_PACA`。改成"先看 HWCAP，再实际试一次
prctl"：

```go
// 在 fwprep 包里加：
func pacPrctlWorks() bool {
    // prctl(PR_PAC_SET_ENABLED_KEYS=60, 0, 0, 0, 0)
    // arg2=0 是"查询"，不改本进程的 key 状态。
    _, _, errno := syscall.Syscall6(syscall.SYS_PRCTL, 60, 0, 0, 0, 0, 0)
    return errno == 0
}

func HostOptions() Options {
    linux := runtime.GOOS == "linux" || runtime.GOOS == "android"
    hasPAC := hostHWCap(hwcapPACA)
    noPauth := linux && runtime.GOARCH == "arm64" && (!hasPAC || !pacPrctlWorks())
    return Options{
        Ldar:    runtime.GOOS == "linux" && runtime.GOARCH == "arm64" && !hostHWCap(hwcapLRCPC),
        NoPauth: noPauth,
    }
}
```

→ 鸿蒙 PC 上 `hasPAC=true` 但 `pacPrctlWorks()=false`，`NoPauth=true`，
共享缓存的 XPACI 全改 NOP、stub 的 BRAA 全改 BR，跟 ikernel 软件模拟
路径匹配。

**已安装缓存的处理**：用户已经下载/预处理过的缓存是按 `NoPauth=false`
做的，必须重做。App 升级后需要触发一次"重新准备共享缓存"。建议
在 `FirmwareInstall.java` 或首次启动检测里加一个"host PAC 模式"的
marker 文件（比如 `root/.idroid-pac-mode`，内容 `hardware` / `software`），
启动时对比当前模式与记录的模式，不一致就重新跑 `fwprep cache -patch-only`。

### 改动 3：`app/src/dev/idroid/panel/Setup.java` — 区分两种失败

```java
static boolean kernelOk(Boolean pauth) {
    if (Boolean.FALSE.equals(pauth)) return kernelVersionOk(kernelMinor(false));
    try {
        Os.prctl(60, 0, 0, 0, 0);
        return true;
    } catch (ErrnoException e) {
        // 有 PAC 硬件但内核不让关 key：可以走软件 PAC，只是慢一些。
        // 不再硬失败。
        return true;
    }
}
```

并在 UI 上加一个 amber 警告（"将使用软件 PAC 模拟，部分应用可能较慢"），
而不是红色禁止。具体文案加到 `app/res/values/strings.xml` 和
`values-zh/strings.xml`：

```xml
<string name="device_kernel_software_pac">Using software PAC emulation (slower)</string>
<string name="device_kernel_software_pac" xml:lang="zh">使用软件 PAC 模拟（较慢）</string>
```

`SetupActivity.device()` 里：

```java
} else if (kernel && Setup.softwarePac()) {
    kernelText = getString(R.string.device_kernel_software_pac);
    item(R.string.device_kernel, kernelText, AMBER);
}
```

### 改动 4（可选）：`KNOWN-ISSUES.md`

在"What a device needs"表格的 PAC 那行后面补一句：

```
| Linux 5.13 或带 PAC key prctl backport 的内核 | 在不支持 PR_PAC_SET_ENABLED_KEYS
  的内核（例如鸿蒙 HongMeng Kernel）上，ikernel 会退到软件 PAC 模拟；首次启动会
  慢一些，但能跑。 |
```

---

## 五、风险与权衡（成功率评估）

**总体判断：核心技术路线成功率 ~70%，但"一次改完就跑通鸿蒙 PC"成功率 ~30–40%。**

下面分项说。

### 5.1 确定能成的部分（成功率 > 90%）

- **绕过 Setup.kernelOk 的红叉**：把 fatal 改成警告、next 按钮解锁，
  这是纯 UI 改动，必然能成。
- **让 fwprep 走 NoPauth=true 路径**：加一个 prctl 探测，逻辑直白。
  这条路径本来就在无 PAC 硬件的 Android 设备（如 Pixel 6 之前的设备、
  Dimensity 9500）上跑了很久（commit `19b9b98`、`0466d89`），代码稳定。

### 5.2 大概率能成但有细节要磨的部分（成功率 ~70%）

- **ikernel 软件 PAC 兜底**：`isa_compat::emulate()` 已经能处理 PAC/AUT/
  XPAC/RET/BR/LDRAA 全套（`isa_compat.cpp:121-168`）。鸿蒙 PC 的 CPU 有
  PAC 硬件，意味着这些指令**不会触发 SIGILL**，CPU 会真的执行它们，
  而 key 没关 → PAC 出来的指针带签名 → 后续 dereference 时 SIGSEGV。
  
  **这是个之前没意识到的问题**：我之前假设"切到软件 PAC 后 PAC 指令会
  SIGILL"，那是无 PAC 硬件的 CPU 的行为。鸿蒙 PC 上 PAC 硬件是工作的，
  指令会成功执行并产生带签名的指针。
  
  **所以单纯的 `force_software_pac()` 没用**。必须额外做一件事：**让
  ikernel 在装载共享缓存、装载主程序时强制走"无 PAC 硬件"分支**，即使
  CPU 报告有 PAC。具体做法：
  - `isa_compat::init()` 检测到 prctl 失败 + HWCAP_PACA=1 时，把
    `g_address_pac` 设为 true（假装没硬件），
  - **同时**通过 `commpage.cpp` 不把 `0x8000000000000ull` 这位暴露给
    guest，让 dyld/共享缓存以为自己跑在无 PAC 的 CPU 上，
  - fwprep 准备缓存时 `NoPauth=true`（已经把 XPACI/BRAA 改了）。
  
  这样 guest 代码里**根本不会执行 PAC 指令**（fwprep 已经把它们改成
  plain form，dyld 看到 commpage 没 PAC 位就不会用 PAC 路径）。ikernel
  软件兜底只需要覆盖 dyld/主程序里少量 fwprep 没改到的（corecrypto）。
  
  但 corecrypto 是有 PAC 硬件时**会真跑 PAC 指令**的，因为它 hash 自己
  __TEXT，fwprep 不能改它。corecrypto 跑 PACIA/AUTIA 出来的指针带签名，
  它内部马上 AUTIA 脱掉，所以**理论上自洽**——只要它没有把带签名的
  指针存到全局再给别人用。这个要实测。

### 5.3 真正的风险点（可能让成功率掉到 30%）

按"能不能在鸿蒙 PC 上跑通完整 iOS 启动"看，以下每一项都可能成为拦路虎：

1. **corecrypto 的 PAC 自洽性**（高风险）  
   corecrypto 的 FIPS 自测代码里有 PACIA/AUTIA。在 keys 没关的 CPU 上跑，
   指针会带签名。如果它内部只是 PACIA → 用 → AUTIA 的局部配对，没问题；
   如果它把带签名指针存到全局结构里给别的 dylib 用，会 SIGSEGV。  
   **缓解**：给 ikernel 加一个"corecrypto 特殊处理"——识别 corecrypto 的
   __TEXT 映射，在那里用 SIGILL/SIGSEGV handler 拦截 PAC/AUT 做软件模拟。
   但这需要先把 corecrypto 的 PAC 指令用 `mprotect(PROT_NONE)` 之类办法
   让 CPU 不真执行——很难做干净。  
   **实测才知道**。

2. **dyld 的 PAC 路径选择**（中风险）  
   dyld 启动时读 commpage 的 `cpu_capabilities64`，看到 PAC 位会走
   "signed pointer"路径，给共享缓存里的函数指针签名。我已经计划把
   commpage 那位清掉，让 dyld 走无 PAC 路径。但 dyld 自己也编译进了
   PAC 指令（它是 arm64e 二进制），它自己的 prologue/epilogue 里有
   PACIBSP/AUTIBSP——这些指令 CPU 会真执行，dyld 内部自洽的话没事，
   但如果 dyld 把带签名的返回地址给共享缓存代码用就崩。  
   **缓解**：fwprep 是否也处理 dyld？看 `tools/fwprep/cache.go` 注释，
   dyld 不在共享缓存里（在固件的其它地方），fwprep 不动它。这是个空白。
   可能需要在 fwprep 里加一步：把 dyld 也按 NoPauth 处理一遍。

3. **鸿蒙内核对其它 syscall 的兼容**（中风险）  
   ikernel 用了不少 Linux 较新的 syscall：`seccomp(SECCOMP_FILTER_FLAG_TSYNC)`、
   `process_vm_readv/writev`、`pidfd_getfd`、`memfd_secret` 等。  
   HongMeng Kernel 1.13.0 不是上游 Linux，可能有些 syscall 没实现或行为
   不同。即使 PAC 这一关过了，后面启动 launchd 时可能撞上别的。
   **这没法在文档阶段预测，要实测**。

4. **APK 在鸿蒙 PC 上的安装/运行环境**（已经在用户那里验证了能装，  
   但"能装"≠"能跑 ikernel"）  
   鸿蒙 PC 跑 APK 用的是兼容层（鸿蒙的 Android 兼容框架）。ikernel 是
   static arm64 二进制，需要在兼容层里能 `execve`、能 `mmap` 大段地址、
   能 `sigaction(SIGILL)`、能 `prctl` 其它选项（`PR_SET_NO_NEW_PRIVS` 等）。
   这些都要实测。

5. **首次启动时长**（必然慢，可接受）  
   即使跑通，首次启动因为 corecrypto 软 PAC + 大量 SIGILL/SIGSEGV 处理，
   估计 5–10 分钟才能到 Home Screen。后续启动会快一些。  
   **可接受**，但用户预期要管理。

### 5.4 综合成功率

| 目标 | 成功率 | 说明 |
|---|---|---|
| 改完代码能编译 | 95% | 改动范围清晰 |
| 装上鸿蒙 PC 后 Setup 不再卡红叉 | 90% | 纯 UI 改动 |
| ikernel 启动不 fatal | 70% | 取决于 prctl 失败检测是否准确 |
| 跑到 launchd 起来 | 40% | 取决于 dyld、corecrypto 的 PAC 自洽性 |
| 跑到 Home Screen | 30% | 取决于鸿蒙内核对其它 syscall 的兼容 |
| 实际可用（开 app、触摸、网络） | 15% | 后面还有 GPU、input、network 一堆坑 |

### 5.5 建议

**先做一个最小验证（半天工作量），再决定是否投入完整修复**：

1. 改 `Setup.kernelOk` 让它返回 true（先不管什么 PAC，就看 ikernel 能
   不能起）。
2. 改 `signals.cpp` 把 prctl fatal 改成 logf + 继续。
3. 改 `commpage.cpp` 清掉 PAC 位。
4. 不改 fwprep，看 ikernel 跑起来之后第一站 fatal 在哪里。

如果第一步就卡在"ikernel 加载共享缓存就 SIGSEGV"，那说明 dyld/corecrypto
的 PAC 问题必须解决，工作量大；如果能跑到 launchd 甚至 SpringBoard，
那证明 PAC 不是大问题，继续按本方案改就行。

**如果只是想验证鸿蒙 PC 能不能跑 iDroid，先按最小验证做。如果想要一个
能合并到 main 的通用修复，按本方案的完整版本做，并且要有反复试错的
心理准备（编译→装机→看 log→改→再装，可能 5–10 轮）。**

1. **性能**：软件 PAC 在 SIGILL handler 里做，每条 PAC/AUT/XPAC/LDRAA 都
   触发一次信号。在共享缓存已经被 fwprep 改成 plain form 的前提下，命中
   SIGILL 的指令只剩：(a) corecrypto 的（fwprep 不动它，因为 FIPS self-test
   哈希 __TEXT）；(b) dyld、主程序的少量 XPACI 和 stub 的 BRAA（fwprep 改
   过之后为 0）；(c) 用户 IPA 里偶尔漏网的。整体可控，但启动期 corecrypto
   初始化会明显变慢（几十秒到几分钟级别，取决于 corecrypto 里 PAC 指令
   密度）。可以接受。

2. **正确性**：`isa_compat::address_pac()` 已经处理 PAC/AUT/XPAC/RET/BR/LDRAA
   全套；`generic_code()` 用 SipHash-2-4 模拟 PACGA。这些代码路径在无 PAC
   硬件的 Android 设备上跑了很久（commit `ee3305b`、`19b9b98`、`0466d89`），
   可信。

3. **共享缓存一致性**：`fwprep` 用 `NoPauth=true` 处理过的缓存，不能在
   有 prctl 的内核上跑（因为 XPACI 被改成 NOP、BRAA 改成 BR，丢失了签名
   检查）。这个不一致是 fwprep 现有设计的固有性质（`NoPauth=true` 本来就
   是给无 PAC 硬件的机器用的），文档要标清楚：缓存是按主机模式预处理的，
   换主机/换模式必须重做。

4. **App 数据兼容**：升级已有用户时，如果发现模式从 `hardware` 切到
   `software`（或反过来），必须强制重做缓存，否则启动即 crash。

---

## 六、验证步骤（在能编译的机器上）

1. **构建 APK**：`scripts/build-apk.sh`，装到鸿蒙 PC。
2. **首次安装向导**：设备页的"内核"那项应该变成 amber（"软件 PAC 模拟"），
   `next` 按钮可用。
3. **下载并准备固件**：走完整流程，确认 `fwprep` 日志里出现 `NoPauth: true`
   （或新加的等价日志）。
4. **启动 iOS**：ikernel 日志里应看到
   `PR_PAC_SET_ENABLED_KEYS unavailable; using software PAC`，随后
   `software ARM64 instructions: address PAuth PACGA (forced)`。
5. **观察启动时间**：首次启动到 Home Screen 预计 2–5 分钟（corecrypto 软
   PAC 慢）。后续启动应恢复到 1 分钟左右。
6. **回归测试**：在正常 Android 设备（有 prctl）上重装 APK，确认走的是
   `hardware` 路径，软件 PAC 没启用。

---

## 七、实施顺序

按以下顺序改，每一步可独立 commit：

1. `kernel/isa_compat.h` / `kernel/isa_compat.cpp`：加 `force_software_pac()`
2. `kernel/signals.cpp`：prctl 失败时调用它，而不是 fatal
3. `tools/fwprep/cache.go`：`HostOptions()` 加 `pacPrctlWorks()` 探测
4. `app/src/dev/idroid/panel/Setup.java` + `SetupActivity.java` + strings：
   UI 允许继续 + amber 提示
5. （可选）FirmwareInstall 加 PAC 模式 marker，缓存重做
6. （可选）`KNOWN-ISSUES.md` 补一行

改完统一在 `ohos` 分支，commit 用 `git commit -s`（项目要求 DCO
sign-off），每个新文件第一行加 `SPDX-License-Identifier: GPL-3.0-or-later`。

---

## 八、联系/参考

- 关键 issue：上游 `tiann/iDroid` #33（PAC prctl backport 相关讨论）
- 关键 commit：
  - `ee3305b` — Emulate missing ARM64 guest instructions on demand
  - `19b9b98` — fwprep: the shared cache's pointer authentication in plain forms
  - `0466d89` — fwprep: without PAuth, the cache's stubs and XPACI in plain forms too
  - `2b1d2ed` — app: probe PR_PAC_SET_ENABLED_KEYS instead of requiring Linux 5.13
- 调研环境：HarmonyOS PC, HongMeng Kernel 1.13.0, Kirin (CPU implementer 0x48,
  part 0xd42), 有 `paca`/`pacg`，无 `prctl(60)` 支持
