# DLCVCAM RK3576 内核编译与更新操作手册

> 适用对象：DLCVCAM (RK3576)  
> 内核版本：6.1.99-rk3576  
> 编译主机：x86_64 Linux (交叉编译)  
> 目标板子：`ssh root@192.168.1.204`

---

## 1. 编译环境准备

确认交叉编译器可用：

```bash
which aarch64-linux-gnu-gcc
# 输出示例：/usr/bin/aarch64-linux-gnu-gcc
```

---

## 2. 编译内核

### 2.1 日期构建编号规则

DLCVCAM 发布内核使用仓库根目录的 `DLCVCAM_BUILD_VERSION` 作为构建编号，
格式固定为：

```text
YYYYMMDDNN
```

其中 `YYYYMMDD` 是发布日期，`NN` 是当天两位序号，从 `01` 开始。例如：

```text
2026072201
```

合入 `master` 前必须把该文件更新为实际合入日期；同一天发布多个内核时依次使用
`01`、`02`、`03`。不要通过修改 `VERSION/PATCHLEVEL/SUBLEVEL` 记录发布日期，
这样可以保持 `uname -r` 和 `/lib/modules/6.1.99-rk3576` 路径稳定。

开发机查看仓库默认构建编号：

```bash
cat DLCVCAM_BUILD_VERSION
make -s dlcvcam-build-version
```

板卡刷入对应内核后查看：

```bash
uname -v
cat /proc/version
```

输出示例：

```text
#2026072201 SMP Wed Jul 22 10:46:10 CST 2026
```

正常发布构建不需要再手工传入 `KBUILD_BUILD_VERSION`。CI 或临时构建仍可显式传入
该变量覆盖仓库值，但交付镜像必须使用 `DLCVCAM_BUILD_VERSION` 中已提交的编号。
建议镜像文件名同时记录构建编号和 Git 短提交，例如：

```text
boot-rk3576-6.1.99-2026072201-e8c10e0f.img
```

### 2.2 初次配置（仅需执行一次）

```bash
cd /home/ypw/kernel

# 加载基础配置
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- lubancat_linux_rk3576_defconfig

# 合并 DLCVCAM 裁剪配置
./scripts/kconfig/merge_config.sh -m .config \
    arch/arm64/configs/dlcvcam_rk3576_kernel_cut.config

# 应用合并后的配置
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
```

### 2.3 增量编译（日常修改后）

```bash
cd /home/ypw/kernel

# 增量编译内核、设备树、模块
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- Image dtbs modules -j8

# 安装模块到目标根文件系统（如需模块支持，如 WiFi/BT 等）
# 替换 /path/to/rootfs 为板子实际根文件系统挂载路径
# sudo make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules_install INSTALL_MOD_PATH=/path/to/rootfs

# 生成 lz4 压缩内核
lz4 -f arch/arm64/boot/Image arch/arm64/boot/Image.lz4

# 打包 boot.img（FIT 格式，含 kernel + dtb + resource）
BOOT_ITS=boot.its ./scripts/mkimg --dtb dlcvcam-rk3576.dtb
```

> 建议用 `-j8`。如果内存较小（如 8GB 以下）出现 `cc1` 被杀死的情况，请改用 `-j4` 或 `-j2`。

编译完成后会生成：
- `boot.img`（~23MB，FIT 镜像）
- `resource.img`（Logo 等资源）

验证：

```bash
mkimage -l boot.img
```

同时确认本次编译使用的日期构建编号：

```bash
make -s ARCH=arm64 O=/path/to/kernel-out dlcvcam-build-version
# 2026072201
```

---

## 3. 烧录到板子

### 方式一：RKDevTool（Windows，官方推荐）

1. 下载 RKDevTool_v3.32 并解压（可从 [LCKFB wiki](https://wiki.lckfb.com/zh-hans/tspi-3-rk3576/img-download/distributed-image.html) 获取）
2. 下载分区表 `TaishanPi-3M-RK3576_Linux.cfg`，导入 RKDevTool
3. 勾选 **boot** 分区，选择生成的 `boot.img`
4. 板子进入 **Loader 模式**：
   - 按住 **REC** 按钮不放
   - 按一下 **RST** 复位键
   - 等待 2 秒后松开 **REC**
5. 点击 RKDevTool 的"执行"按钮烧录

### 方式二：rkdeveloptool（Linux 命令行）

安装工具：

```bash
sudo apt install libusb-1.0-0-dev
# 从 https://github.com/rockchip-linux/rkdeveloptool 编译安装
git clone https://github.com/rockchip-linux/rkdeveloptool.git
cd rkdeveloptool && autoreconf -i && ./configure && make && sudo make install
```

烧录步骤：

```bash
# 1. 板子进入 Maskrom 模式（短接 Maskrom 测试点 + 上电）
#    或进入 Loader 模式（REC + RST）

# 2. 确认设备连接
sudo rkdeveloptool ld
# 应显示：DevNo=1 Vid=0x2207,Pid=0x350b,Maskrom

# 3. 下载并烧录 boot.img
sudo rkdeveloptool db /path/to/RK3576Loader.bin   # 下载 Loader
sudo rkdeveloptool wl 0x8000 boot.img              # 写入 boot 分区（地址见分区表）
sudo rkdeveloptool rd                               # 重启
```

> 地址 `0x8000` 来自 `TaishanPi-3M-RK3576_Linux.cfg` 分区表中 boot 分区的起始偏移。

---

## 4. 完整编译更新脚本（推荐）

> **推荐日常使用仓库根目录的 `build_bootimg.sh`**（见下）。  
> 备份恢复机制（U-Boot FIT 回退 / boot-try、recovery 备用恢复镜像、启动确认服务）在 U-Boot 与 CamOS Admin 中维护：  
> - U-Boot：https://github.com/dl-cv/u-boot/pull/1 （`tools/dlcvcam/` 含启动确认脚本副本）  
> - CamOS Admin：初始化 recovery 分区、安装 boot-try / 看门狗、维护脚本 `dlcvcam_sync_boot_to_recovery.sh`

### 4.1 一键编译

```bash
cd /path/to/kernel   # 本仓库

# 编译并打包统一的 boot.img（同一镜像自动兼容 IMX296 与 AR0521）
./build_bootimg.sh

# 内存较小时降低并行度
./build_bootimg.sh -j4

# 强制重新 defconfig + 合并裁剪配置
./build_bootimg.sh --force-config

# 删除 .config 后走完整初次配置
./build_bootimg.sh --clean-config

# 不自动改写 DLCVCAM_BUILD_VERSION（沿用文件当前值）
./build_bootimg.sh --no-bump
```

统一设备树 `dlcvcam-rk3576.dtb` 同时声明两款相机节点，启动时按硬件 I2C 探测结果自动启用对应驱动：

| 传感器 | I2C 地址 | CSI0 配置 |
|--------|----------|-----------|
| `IMX296`（160W） | `0x1a` | 1 lane、37.125 MHz 板载时钟、PWM 反相 |
| `AR0521`（500W） | `0x36` | 4 lanes、27 MHz 板载时钟、PWM 正相 |

`dlcvcam_rk3576_kernel_cut.config` 同时启用 `CONFIG_VIDEO_IMX296=y` 与 `CONFIG_VIDEO_AR0521=y`。脚本在编译前自动补齐并校验这两项配置，编译后生成单一 FIT 镜像 `boot.img`，两款相机共用同一份固件，无需区分烧录包。

### 4.2 脚本会做什么

1. **构建编号**：按 `DLCVCAM_BUILD_VERSION`（`YYYYMMDDNN`）规则自动递增（见 §2.1）。  
2. **配置**：无合适 `.config` 时执行 `lubancat_linux_rk3576_defconfig` + `dlcvcam_rk3576_kernel_cut.config`，同时启用两款传感器驱动。
3. **编译打包**：编译一次 `Image` / `dtbs` / `modules` → `Image.lz4`，以统一设备树 `dlcvcam-rk3576.dtb` 生成单一 FIT `boot.img`。
4. **交付文件名**（同时保留根目录 `boot.img` 副本）：

```text
boot-rk3576-6.1.99-<YYYYMMDDNN>-<git短sha[.dirty]>.img
```

5. **完整性 sidecar（无签名，仅整包 hash）**：为 `boot.img` 与交付镜像各生成：

```text
<镜像>.sha256         # 整包 SHA-256（sha256sum 格式）
```

交付物就是 **`.img` + `.sha256`**，不再生成 `.dlcvcam.json`。

FIT 镜像本身在打包时已写入各 image 的内嵌 `sha256`（见 `boot.its`）。校验时两层分工：

| 检查 | 依据 | 作用 |
|------|------|------|
| 整包 SHA-256 | `<img>.sha256` | 发现下载截断、拷贝损坏、**传错成另一份合法旧包** |
| FIT 内嵌 hash | boot.img 内 fdt/kernel/resource 的 sha256 节点 | 发现 payload 被改；**不依赖 sidecar** 也能查内容损坏 |

`.sha256` **不能替代签名**，只作运维防呆。

### 4.3 编译完成后

```bash
ls -lh boot.img boot-rk3576-*.img boot-rk3576-*.img.sha256
mkimage -l boot-rk3576-*.img

# 本地再验一次（打包脚本结束时已自检）
python3 scripts/dlcvcam_verify_bootimg.py verify boot-rk3576-*.img --require-sidecar
```

### 4.4 板卡上传后、烧录前校验（推荐）

把**镜像 + `.sha256`（建议连同校验脚本）**一起拷到板子，例如 `/tmp`：

```bash
# 在板卡上（需 python3）
python3 scripts/dlcvcam_verify_bootimg.py verify /tmp/boot-rk3576-....img \
  --require-sidecar
# 退出码 0 才允许烧录；非 0 则重新传输，不要 wl/dd

# 无 python 时也可用：
# sha256sum -c /tmp/boot-rk3576-....img.sha256
```

只带了镜像、没有 `.sha256` 时，仍可只验 FIT 内嵌 hash：

```bash
python3 scripts/dlcvcam_verify_bootimg.py verify /tmp/boot-rk3576-....img
```

对已有镜像补生成 `.sha256`（开发机）：

```bash
python3 scripts/dlcvcam_verify_bootimg.py gen-sidecar boot-rk3576-....img
```

下一步：校验通过后，用第 3 节的 RKDevTool 或 `rkdeveloptool` 烧录，或通过 `dlcvcam-kernel` 软件包经 **CamOS Admin** 在线或离线升级：

```bash
# ./build_bootimg.sh 默认在 dist/ 自动生成 dlcvcam-kernel wheel；
# 也可单独对已有镜像打包并校验：
python3 scripts/dlcvcam_build_kernel_wheel.py \
  --image boot-rk3576-6.1.99-2026120101-287f61ae.img \
  --version 2026.12.1.0 \
  --output-dir dist

python3 scripts/dlcvcam_build_kernel_wheel.py --verify dist/dlcvcam_kernel-*.whl
```

### 4.5 防砖与 recovery（外链，本仓不提供脚本）

| 能力 | 仓库 / 位置 |
|------|-------------|
| boot FIT 坏 → 读 recovery | [u-boot#1](https://github.com/dl-cv/u-boot/pull/1) `fit.c` |
| 合法 FIT 起不来 → boot-try 计数 | 同上；misc@48KiB `DCBT` |
| multi-user 后清计数 | u-boot `tools/dlcvcam/` + **Admin** 安装 confirm unit |
| recovery 备用恢复镜像 status/sync/restore | **CamOS Admin** `dlcvcam_sync_boot_to_recovery.sh` |
| 硬挂复位 | Admin `10-dlcvcam-watchdog.conf`（`RuntimeWatchdogSec`） |
| 升级前 seed recovery / 只写 boot | Admin 内核升级逻辑 |

板端完整说明（sync / boot-try / confirm / 看门狗 / 检查表）：CamOS `docs/admin/DLCVCAM内核防砖与金镜像维护.md`。

**原则（产品路径）：**

- 日常升级**只写 boot**；recovery 为备用恢复镜像，稳定后才手工提升。  
- 不使用完整 userspace bootguard 状态机。  
- 板端安装与操作以 Admin 上述文档及 u-boot `tools/dlcvcam/README.md` 为准。

---

## 附录：常用排查命令

```bash
# 查看 FIT 镜像内容
mkimage -l boot.img

# 完整性校验（整包 + FIT 内嵌 hash，无签名）
python3 scripts/dlcvcam_verify_bootimg.py verify boot.img --require-sidecar

# 查看 eMMC 分区表
fdisk -l /dev/mmcblk0

# 查看当前内核日志中的显示相关日志
dmesg | grep -i "vop\|dp\|hdmi\|drm"

# 查看 USB-C / DP 状态
dmesg | grep -i "typec\|fusb302\|dp_alt"
```

## DLCVCAM UART0 应用通信配置

DLCVCAM 板级设备树关闭 `fiq_debugger`，启用 UART0 M0：TX 为 GPIO0_D4，
RX 为 GPIO0_D5，串口别名为 `serial0`。选择 `console=tty0`，保留本地控制台、
内核日志和 pstore，不配置 UART0 earlycon，也不让 Linux 自动选择串口控制台。
通用 `rk3576-linux.dtsi` 保持不变，不影响其他板型。

要从上电起释放 UART0，还必须配套静默 Loader/U-Boot 和取消串口登录的 rootfs，
通过 SDK 完整固件交付；单独刷 boot.img 或旧内核 wheel 不满足全启动链要求。
Debian 镜像提供手动运行的 `uart0-led-test`，协议与维护步骤见 Debian 仓库 readme。
软件构建不能替代真实上电抓取、电气测量与对端收发验收。
