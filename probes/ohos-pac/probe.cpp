// SPDX-License-Identifier: GPL-3.0-or-later
//
// 鸿蒙 PC PAC / 内核能力探测 —— 独立可执行二进制
//
// 用途：在鸿蒙 PC（HarmonyOS / HongMeng Kernel）上跑，验证 iDroid 对内核
// 的几个关键假设是否成立。不依赖 iDroid 工程，纯 Linux/POSIX。
//
// 编译（在能交叉编译 aarch64 的 Linux/macOS 上）：
//   aarch64-linux-gnu-g++ -static -O2 -o probe probe.cpp
//   # 或用 NDK:
//   $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang++ \
//       -static -O2 -o probe probe.cpp
//
// 推到鸿蒙 PC：
//   hdc file send probe /data/local/tmp/probe
//   hdc shell "chmod 755 /data/local/tmp/probe && /data/local/tmp/probe"
//
// 或者用任何其它办法把二进制丢进鸿蒙 PC 并执行。

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef HWCAP_PACA
#define HWCAP_PACA (1 << 30)
#endif
#ifndef HWCAP_PACG
#define HWCAP_PACG (1 << 31)
#endif
#ifndef HWCAP_JSCVT
#define HWCAP_JSCVT (1 << 14)
#endif
#ifndef HWCAP_LRCPC
#define HWCAP_LRCPC (1 << 15)
#endif
#ifndef PR_PAC_SET_ENABLED_KEYS
#define PR_PAC_SET_ENABLED_KEYS 60
#endif

static void section(const char* name) {
  printf("\n=== %s ===\n", name);
}

static void probe_os() {
  section("OS");
  struct utsname u;
  if (uname(&u) == 0) {
    printf("sysname:  %s\n", u.sysname);
    printf("release:  %s\n", u.release);
    printf("version:  %s\n", u.version);
    printf("machine:  %s\n", u.machine);
  } else {
    printf("uname failed: %s\n", strerror(errno));
  }

  // ostype 是 HarmonyOS 自定义的，Linux 上没有。
  FILE* f = fopen("/proc/sys/kernel/ostype", "r");
  if (f) {
    char buf[128] = {0};
    if (fgets(buf, sizeof buf, f)) printf("ostype:   %s", buf);
    fclose(f);
  }
}

static void probe_cpu() {
  section("CPU");
  FILE* f = fopen("/proc/cpuinfo", "r");
  if (!f) { printf("cannot read /proc/cpuinfo\n"); return; }
  char line[1024];
  int seen = 0;
  while (fgets(line, sizeof line, f) && seen < 4) {
    if (strncmp(line, "Features", 8) == 0 ||
        strncmp(line, "CPU implementer", 15) == 0 ||
        strncmp(line, "CPU part", 8) == 0) {
      printf("%s", line);
      seen++;
    }
  }
  fclose(f);

  unsigned long hw = getauxval(AT_HWCAP);
  printf("AT_HWCAP: 0x%lx\n", hw);
  printf("  HWCAP_PACA  (PAuth address): %s\n", (hw & HWCAP_PACA) ? "yes" : "no");
  printf("  HWCAP_PACG  (PAuth generic): %s\n", (hw & HWCAP_PACG) ? "yes" : "no");
  printf("  HWCAP_JSCVT:               %s\n", (hw & HWCAP_JSCVT) ? "yes" : "no");
  printf("  HWCAP_LRCPC:               %s\n", (hw & HWCAP_LRCPC) ? "yes" : "no");
}

// 测 prctl，但不让进程被 fatal。
static void probe_prctl_one(int opt, unsigned long a2, const char* name) {
  errno = 0;
  int r = prctl(opt, a2, 0, 0, 0);
  int e = errno;
  printf("  prctl(%s=%d, 0x%lx) = %d", name, opt, a2, r);
  if (r != 0) printf("  errno=%d (%s)", e, strerror(e));
  printf("\n");
}

static void probe_prctl() {
  section("prctl");
  // ikernel 用的：
  probe_prctl_one(PR_PAC_SET_ENABLED_KEYS, 0,    "PR_PAC_SET_ENABLED_KEYS(query)");
  probe_prctl_one(PR_PAC_SET_ENABLED_KEYS, 0xf,  "PR_PAC_SET_ENABLED_KEYS(all off)");
  probe_prctl_one(PR_PAC_SET_ENABLED_KEYS, 0x0,  "PR_PAC_SET_ENABLED_KEYS(none)");
  probe_prctl_one(PR_SET_NO_NEW_PRIVS,     1,    "PR_SET_NO_NEW_PRIVS");
  // 看一眼 seccomp 能不能用：
#ifdef PR_GET_SECCOMP
  probe_prctl_one(PR_GET_SECCOMP,          0,    "PR_GET_SECCOMP");
#endif
}

// 用 SIGILL handler 看 PAC 指令到底跑不跑、怎么跑。
static sigjmp_buf jb;
#include <setjmp.h>
static void on_ill(int sig) { siglongjmp(jb, sig); }

static void probe_pacia() {
  section("PAC instruction behaviour");

  struct sigaction sa = {};
  sa.sa_handler = on_ill;
  sigaction(SIGILL, &sa, nullptr);
  sigaction(SIGSEGV, &sa, nullptr);

  uint64_t v = 0x1234567890abcdefULL;
  uint64_t out = 0;

  // pacia x0, x1
  if (sigsetjmp(jb, 1) == 0) {
    asm volatile(
        "mov x1, %[v]\n"
        "mov x0, x1\n"
        ".arch armv8.3-a\n"
        "pacia x0, x1\n"
        "mov %[o], x0\n"
        : [o] "=r"(out)
        : [v] "r"(v)
        : "x0", "x1");
    printf("  pacia (unsigned pointer, keys default): ok, result = 0x%016lx\n", out);
    printf("    pointer changed: %s\n", out != v ? "yes (signed)" : "no (left alone)");
  } else {
    printf("  pacia: SIGILL/SIGSEGV (instruction trapped)\n");
  }

  // autia 一个未签名的指针，在 keys 关掉时应该不动
  out = 0;
  if (sigsetjmp(jb, 1) == 0) {
    asm volatile(
        "mov x1, %[v]\n"
        "mov x0, x1\n"
        ".arch armv8.3-a\n"
        "autia x0, x1\n"
        "mov %[o], x0\n"
        : [o] "=r"(out)
        : [v] "r"(v)
        : "x0", "x1");
    printf("  autia (unsigned pointer, keys default): ok, result = 0x%016lx\n", out);
  } else {
    printf("  autia: SIGILL/SIGSEGV (likely keys on, pointer is not signed)\n");
  }

  // 现在关掉 keys，再看 pacia/autia
  printf("  -- now disabling keys via prctl --\n");
  int r = prctl(PR_PAC_SET_ENABLED_KEYS, 0xf, 0, 0, 0);
  if (r != 0) {
    printf("  prctl failed, cannot test keys-off behaviour\n");
    return;
  }

  out = 0;
  if (sigsetjmp(jb, 1) == 0) {
    asm volatile(
        "mov x1, %[v]\n"
        "mov x0, x1\n"
        ".arch armv8.3-a\n"
        "pacia x0, x1\n"
        "mov %[o], x0\n"
        : [o] "=r"(out)
        : [v] "r"(v)
        : "x0", "x1");
    printf("  pacia (keys off): ok, result = 0x%016lx (should equal input if keys really off)\n", out);
  } else {
    printf("  pacia (keys off): SIGILL/SIGSEGV\n");
  }

  out = 0;
  if (sigsetjmp(jb, 1) == 0) {
    asm volatile(
        "mov x1, %[v]\n"
        "mov x0, x1\n"
        ".arch armv8.3-a\n"
        "autia x0, x1\n"
        "mov %[o], x0\n"
        : [o] "=r"(out)
        : [v] "r"(v)
        : "x0", "x1");
    printf("  autia (keys off): ok, result = 0x%016lx (should equal input if keys really off)\n", out);
  } else {
    printf("  autia (keys off): SIGILL/SIGSEGV\n");
  }
}

// ikernel 用的关键 syscall。
static void probe_syscalls() {
  section("syscalls ikernel depends on");

  // process_vm_readv: 自己读自己
  char src[16] = "hello";
  char dst[16] = {0};
  struct iovec local = {dst, sizeof src};
  struct iovec remote = {src, sizeof src};
  ssize_t n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
  printf("  process_vm_readv: %zd (%s)\n", n, n == (ssize_t)sizeof src ? "ok" : strerror(errno));

  // seccomp 是 ikernel 拦截 svc #0x80 的关键。
#ifdef SYS_seccomp
  // 只测能不能调用，不真的安装 filter。
  errno = 0;
  long r = syscall(SYS_seccomp, 0 /*SECCOMP_SET_MODE_STRICT*/, 0, 0);
  printf("  seccomp(SECCOMP_SET_MODE_STRICT): %ld errno=%d (%s)\n", r, errno, strerror(errno));
  // 注意：STRICT 模式一旦装上就回不来，这里只是看 errno。EINVAL = 不支持，
  // 成功就糟糕了——所以 expected 是 -1。
#else
  printf("  seccomp: SYS_seccomp not defined\n");
#endif

  // pidfd_getfd（5.6+）
#ifdef SYS_pidfd_getfd
  errno = 0;
  long r2 = syscall(SYS_pidfd_getfd, 0, 0, 0);
  printf("  pidfd_getfd(0,0,0): %ld errno=%d (%s)\n", r2, errno, strerror(errno));
#endif

  // mmap 大段地址（ikernel 把 guest 放在固定高位地址）
  void* p = mmap((void*)0x100000000UL, 0x10000,
                  PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (p == (void*)0x100000000UL) {
    printf("  mmap at 0x100000000 (guest range): ok\n");
    munmap(p, 0x10000);
  } else {
    printf("  mmap at 0x100000000: failed (%s)\n", strerror(errno));
  }

  // 更高位
  void* q = mmap((void*)0x180000000UL, 0x10000,
                  PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (q == (void*)0x180000000UL) {
    printf("  mmap at 0x180000000 (dyld shared cache): ok\n");
    munmap(q, 0x10000);
  } else {
    printf("  mmap at 0x180000000: failed (%s)\n", strerror(errno));
  }
}

int main() {
  printf("HarmonyOS PC PAC probe\n");
  printf("PID: %d  UID: %d\n", getpid(), getuid());

  probe_os();
  probe_cpu();
  probe_prctl();
  probe_syscalls();
  probe_pacia();

  printf("\ndone.\n");
  return 0;
}
