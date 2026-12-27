# will_port

## 硬件与底层适配

基于 ESP-IDF 提供芯片信息、Flash 容量、片内堆和 PSRAM 堆容量查询，以及专用 Flash 分区的读取、擦除、写入和只读数据映射。调用者需要在擦写前解除相关映射。

公共接口为 [port.h](include/willos/port/port.h)。生产接口的可执行映射、指令缓存同步及异常接管目前返回不支持。独立探针已可交叉编译，仍需开发板验证。[硬件探针](../../../tests/wcp/port/README.md)
