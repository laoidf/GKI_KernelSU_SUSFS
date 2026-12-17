# wd_esp_ro — 内置只读 ESP 内存读取驱动

## 是什么

- 直接编进 GKI 6.6 vmlinux 的只读进程内存访问驱动（**不是 KPM、不是 LKM**，启动时不需要也不加载任何 `.ko`）。
- 设备节点：`/dev/wd_mem`（misc device，`0600 root:root`）。
- ABI 与前端 `wdi内核/jni/src/WdKpmDriver.h` 完全一致，`wdi内核` 不需要改一行代码。
- 内核侧只提供「按 pid / addr / size 读取目标进程内存」的通道；相机矩阵、人物/物资/载具的数据解析与绘制仍然在前端用户态完成，KPM 全程关闭。

## 只读保证

| 项 | 实现 |
|---|---|
| 读 | `access_process_vm(task, addr, kbuf, size, 0)` |
| 写 | 代码里不存在写路径；`OP_WRITE` 固定返回 `-EACCES` |
| KPM | 不使用（KPM 关闭） |
| 内核 hook | 无 kprobe / ftrace / kretprobe / inline hook |
| 页表修改 | 无，也不暴露 PTE op |
| 输入注入 | 无，不触碰 input 子系统 |
| 游戏注入 | 无，只读取调用方给出的地址 |
| 内核文本修改 | 无 |

`gup_flags == 0`，不带 `FOLL_WRITE`、不带 `FOLL_FORCE`；命中只读/保护页时读取失败返回错误，不会替游戏用户态写内存。

## ABI（与 `WdKpmDriver.h` 逐字节一致）

```
struct wd_req  { u32 op; s32 pid; u64 addr, size, buf, aux; u32 flags, _pad; }  // 48 B
struct wd_info { u32 abi, caps; u64 reads, writes, errs,
                 bytes_read, bytes_written, direct_ok, gup_ok; char ver[32]; } // 96 B

WD_IOCTL_REQ  = _IOWR(0x5744, 1, struct wd_req)
WD_IOCTL_INFO = _IOR (0x5744, 2, struct wd_info)
```

| op | 名称 | 行为 |
|---:|---|---|
| 1 | INFO | 填 `wd_info`（`abi=1`，`caps=0x1`，`ver="wd-esp-ro-1.0"`） |
| 2 | READ | 从 `pid` 的 `addr` 读 `size` 字节到用户 `buf`；返回实际读取字节数（>0） |
| 3 | WRITE | 固定 `-EACCES`（只读驱动，写请求全部拒绝） |
| 4 | MODULE_BASE | `-EOPNOTSUPP`（前端自己读 `/proc/<pid>/maps` 取 libUE4 基址） |
| 5 | BATCH | `-EOPNOTSUPP`（前端 `read_batch` 本来就是循环 `OP_READ`，不依赖内核批量） |
| 7 | VERSION | 同 INFO |
| 其它 | — | `-EOPNOTSUPP`；非 `WD_IOCTL_*` 返回 `-ENOTTY` |

- `caps` 只置 `CAP_READ`（bit0），**不置** `CAP_WRITE`/`CAP_SYM`/`CAP_PTE`/`CAP_GHOST`。
  因此前端 `can_write()==false`、`can_ghost()==false`，写/幽灵页功能自动跳过。
- 单次读取上限 16 MiB（与前端 `kMaxBytes` 一致），超过返回 `-EINVAL`。
- 统计：`reads / bytes_read / gup_ok / errs` 用 `atomic64_t`；`writes / bytes_written` 恒为 0。

## 构建接入（fork 内改动）

1. `.github/workflows/build.yml`
   - 新增 `workflow_call` 输入 `wd_esp_ro`（boolean，默认 false）。
   - 在「备份基准 defconfig」（创建 `$DEFCONFIG.orig`）**之后**增加步骤
     「应用只读 ESP 驱动（wd_esp_ro）」，调用 `scripts/apply_wd_esp.sh`。
     为什么要放在这里：6.1+ 走 bazel，`--defconfig_fragment` 是把
     `$DEFCONFIG.orig` 与 `$DEFCONFIG` 做 diff 生成的；早于备份追加的 CONFIG
     不会被捕获。
   - 编译步骤末尾增加镜像断言：`strings <Image> | grep -q 'wd-esp-ro-1.0'`，
     驱动没进镜像就让 workflow 直接失败，避免"以为编进了其实没进"。
2. `.github/workflows/kernel-custom.yml`（本次成功用的通用工作流）
   - 新增输入 `wd_esp_ro`（默认 true）并传给 `build.yml`。
3. `.github/workflows/kernel-haotian-6-6-118.yml`、`kernel-a15-6-6.yml`
   - 同样新增 `wd_esp_ro` 输入并传给 `build.yml`（haotian 默认 true，a15 默认 false）。
4. `scripts/apply_wd_esp.sh`
   - 复制 `wd_esp/` 到 `$KERNEL_ROOT/common/drivers/wd_esp/`；
   - 在 `common/drivers/Kconfig` 顶层 `endmenu` 前插入 `source "drivers/wd_esp/Kconfig"`；
   - 在 `common/drivers/Makefile` 末尾追加 `obj-y += wd_esp/`（**无条件编译**）；
   - 向 `$DEFCONFIG` 追加 `CONFIG_WD_ESP_RO=y`；
   - 幂等，可重复执行；任何锚点缺失直接报错退出。

> 为什么用 `obj-y` 而不是 `obj-$(CONFIG_WD_ESP_RO)`：
> 2026-12-17 的构建（run `49995706052`）里，`ksu.fragment` 明明包含
> `CONFIG_WD_ESP_RO=y`、apply 步骤也成功，但 Kleaf 的 GKI trim 之后
> 该 config 没有生效，驱动未进 Image（构建在断言处失败）。
> 改为无条件 `obj-y` 后不再依赖该 config 是否存活；`CONFIG_WD_ESP_RO`
> 与 Kconfig 仍然保留（文档/自定义构建用），并且编译末尾仍会断言
> Image 中存在 `wd-esp-ro-1.0`，驱动缺失会直接失败。

## 产物与 96MB 模板（重要）

工作流产出的 `*-boot.img` 固定 64MB，**不能直接刷进 96MB 的 boot_a**。
必须用原厂 96MB `boot_a.img` 作模板，只替换 kernel（和 boot signature / AVB footer 指针）：

```
repack96.exe  <原厂96MB boot_a.img>  <workflow 64MB boot.img>  <输出96MB.img>
```

`repack96` 做的事（与上一版 `boot_a_ghost_base.img` 的生成方式逐字节一致，已用
SHA256 `bf5c5ca2…` 验证）：

1. 取 workflow boot.img 的 4KB 头和 kernel，写入模板；更新 header 的 `kernel_size`；
2. kernel 结束位置到下一个 4KB 边界之间清零（boot signature 对齐）；
3. 把模板里**最后一个 AVB0** vbmeta 块复制到新的 signature 偏移（保持原来 boot
   signature 内容；unlocked 状态 `fastboot boot` 不做 AVB 校验）；
4. 更新模板末尾的 `AVBf` footer：`original_image_size = vbmeta_offset = 新 signature 偏移`，
   `vbmeta_size = 该 AVB0 块大小`；footer 本身仍留在 96MB 末尾；
5. 其余字节（含 96MB 模板尾部）保持不变。

## 启动后验证

```bash
uname -a                                  # 必须 6.6.118-android15-8-gf72a02f47f4b-abogki551678766-4k
getprop sys.boot_completed                # 1
su -c id                                  # uid=0(root) ... context=u:r:ksu:s0
ls -lZ /dev/wd_mem                        # crw------- root root，以及 SELinux label
su -c dmesg | grep wd_esp_ro              # wd_esp_ro: ready, /dev/wd_mem read-only ABI v1
grep kernelsu /proc/modules               # 应该为空：SukiSU 是 built-in，不再加载 MilkSU 的 kernelsu.ko
```

`/proc/cmdline`、`/proc/version` 与预期一致、前端能正常连接 `/dev/wd_mem` 并完成 ESP
读取（`[ + ] 驱动初始化完成`、`[ESP] ... pid ... libue4=...`），即表示只读通道生效。
前端里任何 `write` 功能会因 `-EACCES` / `can_write()==false` 自动失效。

## 安全/流程约束

- 每次新镜像：**先 `fastboot boot` 临时验证**，通过后才考虑 `fastboot flash boot_a`。
- 不修改 boot_b；保留原厂 `boot_a/init_boot_a/vendor_boot_a` 备份。
- 临时启动验证项：能进系统、联网、`uname` 一致、root 正常、无 bootloop、无 init_boot 冲突。
- 不使用 KPM；不把手工 .ko 加载到运行中的手机。
