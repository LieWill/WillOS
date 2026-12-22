# will_mm

[local.h](include/willos/mm/local.h) 提供内部 SRAM 专用堆，独立于普通分配器和 WDSM。每次分配独占一个 4096 字节槽，释放时交还原始地址。栈由 FreeRTOS 在内部 RAM 创建。

[extent.h](include/willos/mm/extent.h) 为普通托管对象提供清零缓冲区。选择 [PSRAM 窗口](../../../docs/vmem.md) 后由 will_mmu 提供页存储。
