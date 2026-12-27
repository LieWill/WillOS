# will_mm

[local.h](include/willos/mm/local.h) 提供内部 SRAM 专用堆，独立于普通分配器和 WDSM。每次分配独占一个 4096 字节槽，释放时交还原始地址。栈由 FreeRTOS 在内部 RAM 创建。

[page_pool.h](include/willos/mm/page_pool.h) 为默认256×4 KiB WDSM提供1 MiB固定PSRAM后备区与四个受检软件驻留段描述符。各32 B的 allocated/valid/mapped/dirty 页位图与WDSM所有权状态联动，替换不搬数据。非标准大小的旧普通实验可用 [extent.h](include/willos/mm/extent.h) 清零缓冲区。选择 [PSRAM 窗口](../../../docs/vmem.md) 后由 will_mmu 提供页存储。
