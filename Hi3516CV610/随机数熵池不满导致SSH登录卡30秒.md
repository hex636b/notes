# SSH 能连上，却要等 30 秒：一次 Linux 启动随机数排查

## 现象

最近在调试一台嵌入式 Linux 设备时，遇到一个很典型的问题：

- 设备刚启动时，`ping` 正常；
- 22 端口也能连上；
- 但 `ssh` 一直停在“连接已建立”，迟迟不出密码提示；
- 大约 30 秒后突然恢复；
- 之后再连就很快；
- 串口登录一直正常。

这个现象很容易让人以为是网络慢、SSH 服务没启动，或者 DNS 反解卡住。实际排查下来，问题出在**内核随机数初始化**上。

## 排查过程

先排除常见原因：

- 网络：`ping`、ARP、路由都正常；
- 端口：22 端口已经监听，TCP 能建立；
- SSH 进程：已经启动，不是没起来；
- host key：早就存在，不是首次生成；
- 系统负载：不高；
- 时间：RTC 已经设置，不是时间跳变。

再看两边的日志。

SSH 服务端出现类似：

```text
Waiting for kernel randomness to be initialised...
```

内核日志里则能看到：

```text
random: crng init done
```

而且这行日志的时间戳大约在启动后 **30.9 秒**。

两条日志正好对上：SSH 在等内核的 CRNG 就绪，内核直到 30.9 秒才完成初始化。

对应的时间线大致是：

```text
0.0s   内核启动
0.6s   RTC 设置系统时间
2.1s   SSH 服务启动，22 端口监听
~4s    网卡 link up，客户端 TCP 连接成功
       SSH KEX 需要随机数 -> getrandom() 阻塞
30.9s  random: crng init done
       KEX 继续，客户端看到登录提示
```

## 原理：熵、输入池和 CRNG

一句话：内核要先攒够足够的熵，才能把 CRNG 初始化；在初始化完成前，任何要密码学随机数的进程都会被挂起。

要理解 SSH 为什么卡，先把三个概念分开：随机数、熵、CRNG。

### 1. 随机数不等于熵

密码学随机数的要求是“不可预测”。内核要产生这种随机数，必须先拿到一些攻击者不知道的信息，也就是熵（entropy），单位是 bit。

但内核并不能真的测量“攻击者到底知道多少”。它只能根据事件来源做一个保守估算，然后把估算值记到输入池的账上。这个“记账”动作，就是后面会反复出现的 credit（计入熵）。

### 2. 输入池：混合和计入熵是两件事

启动过程中，内核会把各种来源的数据混入输入池：

- 中断发生的时间、指令地址、IRQ 号；
- 设备初始化、磁盘 I/O、键盘/触摸事件；
- bootloader 传入的种子；
- 硬件 RNG 读出的数据；
- 用户态通过 `RNDADDENTROPY` 写入的种子。

这里有两个容易混淆的动作：

- `mix_pool_bytes()`：把数据混进池子，改变池的状态；
- `credit_init_bits()`：给这次输入“记熵”，增加 `init_bits`。

只混合、不计入熵，池子的内容会变，但内核不会认为它更“准备好”。这解释了一个常见坑：

> `/dev/hwrng` 已经注册，`/dev/urandom` 也能读，但 CRNG 仍然没有 ready。

因为注册设备、混入数据，并不等于给内核记账了足够的熵。

### 3. CRNG 的状态机

这个内核的 CRNG 有三个状态：

| 状态 | 条件 | 含义 |
| --- | --- | --- |
| `CRNG_EMPTY` | `init_bits < 128` | 几乎没有熵 |
| `CRNG_EARLY` | `128 <= init_bits < 256` | 有少量熵，可以产生输出，但还不算完全安全 |
| `CRNG_READY` | `init_bits >= 256` | 可以安全提供密码学随机数 |

以本设备的内核为例，输入池使用 BLAKE2s，池宽是 256 bits，所以 `POOL_READY_BITS` 也是 256；`POOL_EARLY_BITS` 是它的一半，即 128。不同内核版本的池大小、哈希算法和状态名可能不同，但核心行为一致：CRNG ready 前 `getrandom()` 阻塞，ready 后放行。

当 `init_bits` 第一次达到 256 时，内核会：

1. 用输入池重新初始化 CRNG（这个内核里 CRNG 用 ChaCha20 扩展输出）；
2. 把状态切到 `CRNG_READY`；
3. 唤醒所有等待 `crng_init_wait` 的进程；
4. 打印 `random: crng init done`。

所以 `crng init done` 不是“熵池被填满了”，而是“CRNG 第一次达到可安全使用的阈值”。256 bits 是该内核选定的安全阈值，足够初始化 CRNG 的 256-bit 密钥；它不是要收集无限熵。

一旦 ready，状态不会退回；后续 `getrandom()` 直接返回，不会每次 SSH 连接都重新等 256 bits。

另外，CRNG ready 之后的输出并不是把 256 bits 熵按 bit 花掉，而是用 CRNG 的密钥扩展出大量伪随机流。256 bits 是初始化门槛，不是每次连接的配额。

### 4. getrandom() 到底在等什么

`getrandom(buf, len, 0)` 进入内核后，大致逻辑是：

```c
if (!crng_ready() && !(flags & GRND_INSECURE)) {
    if (flags & GRND_NONBLOCK)
        return -EAGAIN;
    ret = wait_for_random_bytes();
    if (ret)
        return ret;
}
/* CRNG ready：拷贝随机数给用户 */
```

`wait_for_random_bytes()` 会：

- 调用 `try_to_generate_entropy()`，尝试用调度时序自举；
- 在 `crng_init_wait` 等待队列上睡眠；
- 每秒超时一次，检查 CRNG 是否 ready；
- 被信号打断时返回错误。

当 `credit_init_bits()` 把 `init_bits` 推到 256，`crng_reseed()` 会设置 `CRNG_READY`，然后：

```c
wake_up_interruptible(&crng_init_wait);
```

所有等在这个队列上的进程会一起被唤醒。

关键点：

- `getrandom()` 等的是 **CRNG 第一次初始化**，不是等“随机数池被读空后重新填满”；
- 这是全局状态，不是某个进程私有的；
- 所以只要 CRNG 提前 ready，所有依赖它的程序都会一起受益。

### 5. /dev/random、/dev/urandom 和 flags

| 接口 | CRNG ready 前 | 安全性 |
| --- | --- | --- |
| `/dev/random` | 阻塞等待 | 密码学安全 |
| `getrandom(..., 0)` | 阻塞等待 | 密码学安全 |
| `/dev/urandom` | 不阻塞 | 早期输出可能可预测 |
| `getrandom(..., GRND_INSECURE)` | 不阻塞 | 明确放弃等待，适合非密钥用途 |
| `getrandom(..., GRND_NONBLOCK)` | 返回 `EAGAIN` | 由调用者决定是否重试 |

`/dev/random` 在该内核里的语义与 `getrandom(..., 0)` 基本一致；`/dev/urandom` 则不会等 CRNG ready。SSH 这种场景必须用密码学安全的随机数，所以不能简单改成读 `/dev/urandom` 来“绕过”等待。

### 6. SSH 为什么卡在 KEX

SSH 不是 TCP 连上就能登录。TCP 之后还有 SSH 传输层握手：

1. 协议版本交换；
2. `KEXINIT`：双方列出支持的算法；
3. 密钥交换：DH/ECDH，生成临时密钥；
4. 生成会话 ID、加密密钥、MAC 密钥；
5. `NEWKEYS`，之后才进入用户认证。

其中 cookie、临时私钥、会话密钥都需要密码学随机数。dropbear 在 KEX 前会调用 `getrandom()`；如果 CRNG 没 ready，它就停在这里。

此时：

- TCP 连接已经建立，所以端口探测是通的；
- SSH 服务进程已经存在，所以不是“服务没启动”；
- 客户端还没看到密码提示，因为 KEX 还没完成；
- 串口不经过 SSH，所以正常；
- 内核 `crng init done` 后，KEX 继续，登录突然恢复。

如果 host key 不存在，dropbear 启动时还会先生成 host key，这是另一个随机数阻塞点。本文的现象是 host key 已存在，卡在每次连接的 KEX。

### 7. 为什么嵌入式设备要等 30 秒

- 没有启用硬件 RNG；
- bootloader 没有向内核传种子；
- 启动早期中断少；
- 中断熵按批次估算，每批只记很少的 bit；
- 内核自己的 `try_to_generate_entropy()` 自举也慢；
- 没有磁盘、输入设备等额外熵源。

所以 256 bits 可能要几十秒。具体时间取决于平台和启动负载，30 秒只是本文设备上的实测值。这里要强调：

- 系统时间不是熵；
- NTP 同步不是熵；
- MAC 地址、设备型号可能被混入池子，但不一定被计入熵；
- 读 `/dev/urandom` 不阻塞，也不代表输出适合生成密钥。

### 8. 为什么“只开 CONFIG_HW_RANDOM”可能没用

这正好对应前面的“混合”和“计入熵”的区别。

硬件 RNG 注册时，hwrng core 会调用 `add_early_randomness()`。这个函数走的是：

```c
add_device_randomness(rng_buffer, bytes_read);
```

`add_device_randomness()` 只混合，不计入熵，所以它不能把 CRNG 推到 ready。

真正给 CRNG 记账的是 `khwrngd` 线程：

```c
add_hwgenerator_randomness(buf, len, len * quality * 8 >> 10);
```

`add_hwgenerator_randomness()` 会 `mix_pool_bytes()`，然后 `credit_init_bits(entropy)`。如果驱动没有设置 `quality`，`current_quality` 为 0，`khwrngd` 不会启动，自然就没有人给 CRNG 记账。

这也是后面方案二里必须设置 `quality` 的原因。

## 这不是 dropbear 独有的问题

CRNG 是全局资源。任何在 ready 之前调用 `getrandom()` 或 `/dev/random` 的程序，都可能停在同一扇门前。常见受害者：

| 场景 | 典型程序/操作 | 表现 |
| --- | --- | --- |
| 远程登录 | OpenSSH/dropbear、scp、sftp、git over SSH | 端口通，首次登录卡 |
| TLS/HTTPS | nginx、Apache、HAProxy、curl、wget、OpenSSL | 服务启动或首次请求卡 |
| 密钥/证书 | ssh-keygen、dropbearkey、openssl、certbot、keytool | 首次启动生成密钥卡 |
| 磁盘加密 | cryptsetup/LUKS、dm-crypt | 启动解锁/格式化卡 |
| 包管理 | apt、apk、opkg、dnf | 更新/下载卡 |
| 容器/编排 | Docker、containerd、kubelet、etcd | TLS bootstrap/证书卡 |
| 数据库/中间件 | Redis run_id、PostgreSQL/MySQL TLS、Kafka | 启动或首次连接卡 |
| 语言运行时 | PHP session、Python multiprocessing、Java SecureRandom、Node crypto | 首次请求/导入卡 |
| 网络接入 | DHCP、wpa_supplicant、蓝牙配对 | 拿不到 IP / Wi-Fi 连不上 |
| 系统/业务 | machine-id、dbus-uuidgen、首次激活/配网 | 首次启动卡 |

注意：不是所有随机数调用都会阻塞。`/dev/urandom`、`GRND_INSECURE`、`GRND_NONBLOCK` 不会等；某些库内部用 `/dev/urandom`，所以同一个程序在不同系统/版本上表现可能不同。

## 方案一：用户态注入种子

最快的验证方式，是在启动早期把上一次 boot 保存的种子注入内核。

Linux 提供了 `RNDADDENTROPY` ioctl，可以把一段数据混入输入池，并“计入”指定的熵位数。这个内核的 CRNG 就绪阈值是 256 bits，所以注入 32 字节种子并把 `entropy_count` 设为 256，就能立即触发 `crng init done`。

这里要注意：**32 字节本身不等于 256 bits 熵**，是 `entropy_count = 256` 让内核把它记账为 256 bits。内核信任 root 的这个估计，所以种子的质量和保密性很重要；`RNDADDENTROPY` 也需要 `CAP_SYS_ADMIN` 权限。

核心代码大致如下：

```c
#include <fcntl.h>
#include <linux/random.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

int inject_seed(const unsigned char *seed, size_t len)
{
    int fd = open("/dev/random", O_RDWR);
    if (fd < 0)
        return -1;

    struct rand_pool_info *info = malloc(sizeof(*info) + len);
    if (!info) {
        close(fd);
        return -1;
    }

    info->entropy_count = 256;   /* bits */
    info->buf_size = len;
    memcpy(info->buf, seed, len);

    int ret = ioctl(fd, RNDADDENTROPY, info);

    free(info);
    close(fd);
    return ret;
}
```

然后把调用放在 init 脚本里、SSH 服务启动之前。很多嵌入式系统使用 BusyBox init，`sysinit` 阶段的脚本会先执行完，之后才进入 `respawn` 启动 SSH 服务，所以顺序是有保证的。

### 闪存写入问题

第一版实现是“每次启动都写回一个新种子”。32 字节看起来不多，但在 raw NAND / UBIFS 这类环境里，一次写入可能伴随文件系统元数据、日志和擦除块操作。调试设备经常重启，长期下来并不友好。

后来改成默认**只读**：

1. 启动时读取种子文件；
2. 注入 256 bits；
3. 直接退出，不写回。

只有显式传入刷新周期时才更新种子，例如 30 天一次：

```sh
seed-helper /etc/random-seed 2592000
```

另外还有几个细节：

- 读取时使用 `O_NOATIME`，避免读一次就更新 atime；
- 如果 RTC 明显不可信，跳过刷新，避免每次启动都认为种子“过期”；
- 种子文件权限设为 `0600`；
- 刷新时先写临时文件，再 `rename`，并 `fsync`。

### 实测结果

在设备上验证：

- `crng init done`：**30.943s → 1.926s**；
- 首次 SSH 登录：约 **0.3s**；
- 重启后种子文件的 mtime 和 sha256 都不变，确认正常启动是 0 次写入。

代价是同一个 32 字节种子会一直复用。内核每次启动仍会混入设备、中断时序等随机性，但跨启动的新鲜熵不如每次重写。对调试板可以接受；生产环境更建议使用硬件 RNG，或者给每台设备独立种子。

另外，种子文件必须随 rootfs 一起打包。如果文件缺失，helper 不会自动创建，首次启动仍会退回内核自然初始化。

## 方案二：启用硬件 RNG

更彻底的方案是使用芯片内置的 TRNG。

> 说明：硬件 RNG 部分的代码路径已经编译通过，最终启动耗时需要以实际上板日志为准。

这台设备的设备树里已经有 TRNG 节点，内核源码里也有对应的厂商驱动。打开配置：

```text
CONFIG_HW_RANDOM=y
```

在这个厂商内核里，打开 `CONFIG_HW_RANDOM` 后会把厂商 TRNG 驱动一起编进内核，不需要额外的配置符号。

### 只开配置还不够

如果只打开配置、驱动没有设置 `quality`，通常会出现：`/dev/hwrng` 已经存在，但 `crng init done` 仍然很晚。原因是厂商驱动没有设置 `quality`：

```c
g_rng->name = pdev->name;
g_rng->read = trng_read;
/* 没有设置 g_rng->quality */
```

hwrng core 里是这样取值的：

```c
current_quality = rng->quality ? : default_quality;
```

`default_quality` 默认是 0。于是：

- `/dev/hwrng` 会注册；
- 但 `khwrngd` 填充线程不会启动；
- 启动阶段只会调用一次 `add_early_randomness()`，它走的是 `add_device_randomness()`，**不计入熵**；
- CRNG 仍然要等内核自己慢慢收集熵。

### 设置 quality

给驱动补上：

```c
g_rng->quality = 1024;
```

`quality` 表示“每 1024 bits 输入按多少 bits 熵计入”。设为 1024 就是按满熵计入。

但 `quality` 不是越大越好：它是对硬件熵质量的估计。TRNG 如果有偏差，盲目设 1024 会高估熵；生产环境应结合厂商数据或实际测试来确定。

之后 `khwrngd` 会启动，循环读取 TRNG，并调用：

```c
add_hwgenerator_randomness(buf, len, len * quality * 8 >> 10);
```

如果驱动一次返回 4 字节：

```text
4 * 1024 * 8 / 1024 = 32 bits
```

读 8 次就是 256 bits，正好达到 CRNG 就绪阈值，`crng init done` 会明显提前。

预期的启动日志类似：

```text
Succeed to load trng.
random: crng init done
```

同时可以看到：

```sh
ls -l /dev/hwrng
cat /sys/class/misc/hw_random/rng_current
```

### 需要验证的点

硬件 RNG 方案从代码路径上更干净：不用种子文件，不写闪存，每次启动都有新的硬件熵。

但上板后要重点确认：

- TRNG 驱动是否真的 probe 成功；
- `/dev/hwrng` 是否存在；
- 是否反复出现：

```text
hwrng: no data available
```

如果出现，说明 TRNG 没有正常出数，需要继续检查时钟、电源、复位和 FIFO 状态。

另外，不同内核版本的 `add_hwgenerator_randomness()` 实现可能不同。有的版本在 CRNG 未就绪时会先等待，这时硬件 RNG 线程自己也帮不上忙，需要优先考虑 bootloader seed 或早期种子注入。实际以自己内核的源码为准。

## 其他方案

### Bootloader 传种子

内核支持 `CONFIG_RANDOM_TRUST_BOOTLOADER`，bootloader 可以通过 `rng-seed` 把种子传给内核。对应内核函数是：

```c
void add_bootloader_randomness(const void *buf, size_t len)
{
    mix_pool_bytes(buf, len);
    if (trust_bootloader)
        credit_init_bits(len * 8);
}
```

也就是说，它会先混合种子；只有 `CONFIG_RANDOM_TRUST_BOOTLOADER=y` 时，才会按 `len * 8` 计入熵。只传了 `rng-seed` 但没开 trust，可能仍然不会 ready。

如果 bootloader 本身有 RNG，这是很干净的做法，但依赖 bootloader 支持。

### systemd-random-seed

如果系统使用 systemd，`systemd-random-seed.service` 会在启动时加载保存的种子，原理与方案一类似。但很多嵌入式 BusyBox 系统没有 systemd，需要自己实现。

### haveged / rngd

这类用户态守护进程启动较晚，对“刚启动就要 SSH”的场景帮助有限。它们更适合系统运行起来之后补充熵，而不是解决首连卡顿。

### NTP / 时间同步

时间不是熵。NTP 可以让日志时间准确，但不能让 CRNG 提前就绪。

### 修改 SSH 服务，让它不等随机数

不建议。SSH 的密钥交换必须使用密码学安全的随机数，跳过等待会生成弱密钥，属于降低安全性。

## 方案对比

| 方案 | 启动早期可用 | 是否写闪存 | 备注 |
| --- | --- | --- | --- |
| 用户态注入种子 | 是 | 可做到只读 | 依赖预置种子，可能复用 |
| 硬件 RNG | 是 | 否 | 需要驱动和 quality 正确 |
| Bootloader 传种子 | 是 | 否 | 需要 bootloader 支持 |
| haveged / rngd | 较晚 | 否 | 对首次 SSH 帮助有限 |

## 验证方法

启动后可以这样检查：

```sh
dmesg | grep -E 'crng init done|hwrng|trng'

ls -l /dev/hwrng
cat /sys/class/misc/hw_random/rng_current
```

如果怀疑某个程序被卡在 `getrandom()`，可以看它的等待点和系统调用：

```sh
cat /proc/<pid>/wchan
cat /proc/<pid>/stack
cat /proc/<pid>/syscall
strace -p <pid>
```

常见信号是 `wchan` / `stack` 出现 `wait_for_random_bytes`，或者 `strace` 里 `getrandom(...)` 一直不返回。进程状态通常是 `S`（可中断睡眠），不是 `D`。

粗测 `/dev/random` 是否还会阻塞：

```sh
timeout 1 dd if=/dev/random of=/dev/null bs=1 count=1 2>/dev/null \
  && echo "random ready" || echo "random blocked"
```

更准确的方式是写一个小程序调用 `getrandom()`，看它是否立即返回。

最后测首次 SSH 耗时：

```sh
time ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
  user@device true
```

另外，不要只看 `/proc/sys/kernel/random/entropy_avail`。它反映的是输入池的状态，不一定能直接代表 CRNG 是否已经 ready。最可靠的信号还是：

- `crng init done` 的时间；
- `getrandom()` 是否还会阻塞；
- 首次 SSH 的实际耗时。

## 总结

这次排查最大的收获是：**SSH 能连上，不代表 SSH 已经准备好工作。**

几个关键点：

1. `ping` 和 TCP 握手由内核完成，不经过用户态 `getrandom()`，所以网络看起来是通的；
2. SSH KEX 需要密码学安全的随机数，`getrandom()` 在 CRNG ready 前会阻塞；
3. `crng init done` 表示 CRNG 第一次达到 256 bits 的就绪阈值，不是“熵池被填满”；
4. “混合数据”和“计入熵”是两回事：`add_device_randomness()` 只混合，`add_hwgenerator_randomness()` 和 `RNDADDENTROPY` 才会 credit；
5. 嵌入式设备启动早期熵很少，没有硬件 RNG 或 bootloader 种子时，可能要等几十秒；
6. 用户态注入种子适合快速验证和临时修复，但要注意闪存写入和种子复用；
7. 硬件 RNG 是更干净的方案，但驱动里的 `quality` 必须设置正确，否则 `/dev/hwrng` 存在也不代表内核会计入熵；
8. 验证时看 `crng init done` 的时间和首次 SSH 耗时，不要只看端口是否监听。

如果你也遇到“SSH 端口通、但登录要等半分钟”的情况，可以先看看内核日志里 `crng init done` 出现在什么时间。很多看似网络问题的现象，最后都会落到随机数上。
