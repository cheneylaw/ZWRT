# zte-pvt-diag

ZX279132 的 PVT 温感定位工具。**默认只读 topcrm，不扫地址。**&#8203;

## 实机结论（2026-12-11，G7615 / r38662）

先说结果，省得再走弯路：

| 地址 | 实测 |
|---|---|
| `0x10e00000`–`0x10e4f000` | 可读，80 页，内容已 dump |
| `0x10e50000` | **oops → 重启** |
| `0x10e60000` | **oops → 重启** |
| `0x10e70000` | **oops → 重启**（`enable_gates=0/1` 各试一次） |
| `0x10d09000` | **oops → 重启**（LSP0 窗口） |
| `0x14f12000` | **oops → 重启**（LSP1 窗口） |

**关键更正：`copy_from_kernel_nofault()` 在这个 SoC 上兜不住。**&#8203;
三份扫描日志里 `FAULT` 行数都是 **0**；每个坏页之后系统直接复位。
`panic_on_oops=1` + `panic=3`，实测恢复 15–32 s，走的是 **panic 路径**，不是看门狗
（看门狗 timeout 是 60 s）。原因是 synchronous external abort 由 `do_mem_abort`
处理，不在 `copy_from_kernel_nofault` 的 extable 覆盖范围里。

所以 **`scan=1` 是有代价的：撞到第一个空洞页就重启**。日志每页先 fsync，
复位后 `cat /root/pvt-scan.log` 最后一行就是肇事页 —— 这仍然有效。

## 那什么能安全做

`topcrm @ 0x10e10000` 是已验证可读的，写它的**门控寄存器**不会 oops
（只 OR 位、只开时钟，不改 PLL/mux）。所以主线玩法是**从时钟侧反推 PVT**。

### 1. 看哪些位真的能写

```sh
insmod /lib/modules/$(uname -r)/zte-pvt-diag.ko probe_bits=1 enable_gates=0
cat /root/pvt-scan.log
rmmod zte_pvt_diag
