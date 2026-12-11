# zte-pvt-diag

ZX279132 的 PVT 温度传感器定位工具。**只读**，默认不自动加载。

## 为什么需要它

`zx279133` 的 PVT 在 `0x10e70000`。照搬到 ZX279132 上，驱动在第一次 `readl(base + 0x20)`
时触发 `synchronous external abort`，内核直接 panic 并进入重启循环。

在没确认地址之前不能再用 `readl` 去试。这个模块把同一件事换成 `copy_from_kernel_nofault()`：
它带异常表修复，外部 abort 会变成 `-EFAULT` 返回值，**不会 panic**。

## 它能回答两个问题

1. `0x10e00000–0x10e80000` 里**哪些 4 KiB 页真的应答读**；
2. 应答的页长什么样（是不是 PVT 的 `CTRL/TRIM/STATUS/TEMP/VOLT/CONFIG` 布局）。

## 跑

```sh
insmod /lib/modules/$(uname -r)/zte-pvt-diag.ko
cat /root/pvt-scan.log
rmmod zte-pvt-diag
```

日志同时进 `dmesg`。`rmmod` 会把两个时钟门控恢复原值。

因为**每访问一页之前先 fsync 一行日志**，万一某页不是 abort 而是把总线挂死、看门狗 10 秒复位，
重启后打开 `/root/pvt-scan.log`，最后一行就是出事的页。

## 参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `base` | `0x10e00000` | 扫描起点 |
| `span` | `0x80000` | 扫描长度（128 页） |
| `enable_gates` | `1` | 先打开两个 PVT 时钟门控（`topcrm+0x30` bit12、`topcrm+0x40` bit0），日志记录改前/改后 |
| `focus` | `0` | 只细看某个物理地址，dump 0x100 字节 |
| `convert` | `0` | 在 `focus` 上跑一次 PVT 转换（**会写**该页的 CTRL/TRIM/CONFIG） |
| `log_path` | `/root/pvt-scan.log` | 日志位置。想完全不写 Flash 就用 `log_path=/tmp/pvt-scan.log`（但复位后日志就没了） |

```sh
# 只看时钟关着时的可读性
insmod zte-pvt-diag.ko enable_gates=0
# 扫别的窗口
insmod zte-pvt-diag.ko base=0x10e00000 span=0x100000
# 已经确认某页是 PVT，跑一次转换拿 raw 和电压
insmod zte-pvt-diag.ko focus=0x10e70000 convert=1
```

## 三种结果怎么读

| 日志现象 | 结论 | 下一步 |
|---|---|---|
| `0x10e70000 OK`，`+0x08` 的 bit10 = 1 | 地址一直是对的，问题在门控位 | 找 132 真正的 `pvt_pclk` 门控 bit |
| `0x10e70000 FAULT`，但某页 `OK` 且布局像 PVT | 地址错了 | 把 dts 里的 `reg` 改成那个地址 |
| 除 `0x10e10000`(topcrm) 外全 `FAULT` | 不在这个窗口，或整段对非安全世界关闭 | 换窗口扫，或走"问上游" |

## 风险

- 探测本身：外部 abort 被 fixup 吃掉；最坏是总线挂死 → 看门狗 10 秒复位，可恢复。
- `enable_gates=1` 会写 `topcrm+0x30` bit12 / `topcrm+0x40` bit0 两个位（读-改-写，其余位不动）。
  这两个位是 133 的驱动定义，132 上是否同一个含义未验证，但**只是打开时钟**，不会关任何东西。
- `convert=1` 是唯一会写寄存器组的路径，只写 `focus` 指向的那一页，默认关闭。
- 默认日志写在 `/root`（overlay），会占 **20–40 KB Flash**、一两个擦除块。这是为了复位后还能知道死在哪一页；
  不想写 Flash 就加 `log_path=/tmp/pvt-scan.log`。
- 全程不碰分区，不写 `saveenv`，不改 bootloader。
