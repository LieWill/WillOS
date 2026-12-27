# ESP32-C61 N8R2 硬件探针

本固件使用独立分区表，会在 will_probe 分区首个扇区执行两次擦除和写入，测试后擦除该扇区。只在可重刷的测试板上运行。app_main 通过 ESP_ERROR_CHECK 报告意外的硬件或驱动结果。

```bash
. ~/esp/esp-idf-v6.1.1/export.sh
idf.py -C tests/wcp/port -B ~/will-port-build build
idf.py -C tests/wcp/port -B ~/will-port-build -p /dev/ttyACM0 flash monitor
```

port,info 输出核数、芯片修订、Flash 字节数、片内堆和 PSRAM 堆字节数。预期 psram、flash_read_write_remap 和 task_block_resume 各输出 PASS。Flash 测试用不同数据验证第二次重新映射后的读取。记录模块型号、ESP-IDF 版本、全部串口结果及重启行为。

任务探针验证 FreeRTOS 普通任务的阻塞和唤醒。取指异常恢复、可执行映射和指令缓存同步仍需单独验证。公共接口对应路径返回 ESP_ERR_NOT_SUPPORTED。分区读写遵循 ESP-IDF 的对齐和缓存约束，调用者应在擦写之前解除映射。ESP-IDF 的 [C61 MMU 文档](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32c61/api-reference/system/mm.html) 和 [SPI Flash 文档](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32c61/api-reference/peripherals/spi_flash/index.html) 提供 API 依据。当前仅完成编译验证。

调度探针使用 `will_sched` 启动线程，检查协作暂停、恢复、取消和结果回收。启用 ESP Timer 运行统计后，采样至少间隔 100 ms。预期输出 `port,sched_snapshot,可用片内堆字节,FreeRTOS任务数,CPU负载千分比` 和 `port,scheduler,PASS`。若复用早期构建目录，请使用新构建目录生成带运行统计的配置。

## 可选取指实验

以下单独构建会开启 Flash 指令映射和故意取指异常。默认探针关闭这两项。仅在测试板上刷写这个镜像。实验版先运行常规探针，再运行指令测试。

```bash
idf.py -C tests/wcp/port -B ~/will-port-experimental \
  -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.experimental' build
idf.py -C tests/wcp/port -B ~/will-port-experimental -p /dev/ttyACM0 flash monitor
```

实验固件通过 ESP-IDF 的指令地址映射执行两个固定的短函数。写入目标为 will_probe 同一个扇区，且两次映射之间重新擦写与同步。期望分别输出 42 和 54，随后输出 `port,instruction_remap,PASS`。记录映射虚拟地址、返回值和任意 ESP-IDF 错误。取指异常实验输出 `port,instruction_fault,BEGIN`，跳向地址 0，并由现有 SDK panic 路径记录 mepc、mcause 和 mtval 后停机。若指令映射实验先失败，可在 menuconfig 关闭它后单独编译异常探针。该日志用于识别异常，只能证明观测到的触发路径。
