# 鸿蒙 PC 最小验证 — 操作手册

**目标**：用最小代价搞清楚 iDroid 在鸿蒙 PC 上跑不通的真正原因。
不改 fwprep，不做完整修复，只改 3 个文件 9 行代码，看 ikernel 能走到哪一步。

---

## 这个 patch 是什么

`minimal-probe.patch` 是一个**诊断用 patch**，做三件事：

1. **App 向导跳过 PAC 检测**（`Setup.kernelOk` 直接 `return true`）：
   让你能点击"下一步"，走到下载固件那一步。
2. **ikernel 把 PAC prctl fatal 改成 logf**（`signals.cpp:thread_prepare`）：
   ikernel 启动时即使 prctl 失败也不退出，继续往下走。
3. **commpage 不给 guest 暴露 PAC 位**（`commpage.cpp:capabilities`）：
   dyld 看到 `cpu_capabilities64` 没 PAC 位，会走"无 PAC"代码路径，
   不给共享缓存里的指针签名。

**这个 patch 不是修复**。它故意让 ikernel 在一个潜在不安全的状态下运行，
目的是看真正的失败点在哪。**绝对不要合到 main**。

---

## 在能编译 APK 的机器上怎么做

前置：你已经在某台 macOS / Linux 机器上能正常编译 iDroid（按
`docs/building.md` 配好 NDK、iOS SDK 等）。

### 1. 拉代码 + 切到 ohos 分支

```sh
git clone <你的 iDroid fork> idroid-ohos
cd idroid-ohos
git checkout ohos
# 确认看到 docs/ohos-pac-fix.md
ls docs/ohos-pac-fix.md
```

### 2. 应用最小验证 patch

```sh
git apply docs/ohos-minimal-probe/minimal-probe.patch
git diff --stat
# 应该看到 3 个文件改动
```

或者手动改这三处（看 patch 内容也行，改动极小）。

### 3. 编译

```sh
# 编 ikernel（静态 arm64 二进制）
scripts/build.sh

# 编 fwprep（Android 版，给 app 用）
scripts/build-fwprep.sh

# 打 APK
scripts/build-apk.sh
# 产物：build/apk/idroid.apk
```

**用你自己的签名 + 包名**，参考 `KNOWN-ISSUES.md` 的"The signing key"
一节，官方 key 装出来的会覆盖正式版。

### 4. 装到鸿蒙 PC

鸿蒙 PC 上装 APK 的方式你已经知道了。装上后**先不要打开**，先把日志
通道打开。

### 5. 抓日志

鸿蒙 PC 上有 `hilog`。在鸿蒙 PC 的终端里：

```sh
# 抓 iDroid 的全部日志，写到本地文件
hilog | grep -i idroid > /tmp/idroid.log &

# 或者更宽一些，所有跟 ikernel 相关的：
hilog | grep -iE 'idroid|ikernel|launchd' > /tmp/idroid.log &
```

如果 hilog 抓不到（鸿蒙可能限制第三方 app 的日志），退而求其次用
iDroid 自己的 log：
- 进 iDroid → 长按图标 → Settings → Share logs → 导出 zip
- 关键文件：`ikernel.log`（ikernel 进程的 stderr）

### 6. 启动 iDroid 并观察

打开 iDroid → 走完安装向导（应该能走过"设备"页了）→ 下载固件 → 准备
→ 启动。

观察几个关键节点：

| 阶段 | 看什么 | 失败含义 |
|---|---|---|
| App 设备页 | 不再卡红叉，能点 Next | Setup 改动生效 |
| 固件准备阶段 | `fwprep` 跑完，没报错 | fwprep 路径 OK |
| 第一次启动 | ikernel 启动日志第一行 | ikernel 能 `execve` 起来 |
| ikernel 内部 | 是否出现 `MINIMAL-PROBE prctl...` | prctl 失败的检测到了 |
| dyld 加载 | 是否出现 dyld 相关日志 | dyld 走无 PAC 路径 |
| launchd | 是否看到 launchd 起来 | 用户态开始跑 |
| SpringBoard | 是否看到 SpringBoard / Home Screen | 最关键的一步 |

### 7. 报告失败点

把整个 `ikernel.log` 抓下来。**最重要的是第一次出现 fatal / SIGSEGV /
crash_report 的位置**。

把日志带回到这个仓库，我们就能定位下一步怎么改。

---

## 预期结果

### 最好的情况（~30%）

ikernel 一路跑到 launchd、SpringBoard 起来，能看到 iOS Home Screen。
说明鸿蒙内核兼容度比我们预想的好，PAC 不是大问题。接下来按
`docs/ohos-pac-fix.md` 的完整方案改 fwprep + Setup UI 就行。

### 中等的情况（~40%）

ikernel 启动到 dyld 或 launchd 就 SIGSEGV。日志里会有：
```
crash_report: illegal instruction
或
crash_report: fault (SIGSEGV at 0x...)
```
这说明 dyld 或 corecrypto 的 PAC 自洽性有问题，需要按完整方案 §5.3
处理。工作量上升，但还能做。

### 最坏的情况（~30%）

ikernel 启动就 fatal，日志停在非常早的位置（比如 `mmap` 失败、
`seccomp` 失败、`sigaction` 失败）。说明鸿蒙内核对其它 syscall 也不
兼容，那就不是 PAC 的问题，需要先做大量的"鸿蒙内核 syscall 兼容性"
工作，本方案这条路可能走不通。

---

## 如果一切顺利，下一步

把这个 patch `git revert` 掉（或者重新 clone），然后按
`docs/ohos-pac-fix.md` 的"六、实施顺序"做完整修复。

---

## 如果想放弃

把 ohos 分支留着，把日志和失败点写进 `docs/ohos-minimal-probe/findings.md`，
后人接手能省半天。

---

## 注意事项

- 这个 patch **不要合到 main**。它是为了在鸿蒙 PC 上诊断用的。
- 装在鸿蒙 PC 上的 APK **不要当作正式版用**，行为未定义。
- 抓日志用 `scripts/sym.sh 0x...` 可以把 ikernel 里的地址符号化。
- 鸿蒙 PC 上 hilog 可能没权限抓全，必要时用 `Settings → Share logs`
  走应用内导出。
