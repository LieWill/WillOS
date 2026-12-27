# will_wcode

实验性固定地址 XIP 分页见 [设计与限制](../../../docs/code-paging.md) 和 [测试工程](../../../tests/code/README.md)。
## 分布式代码目录与加载准备

维护函数 ID 到代码单元的映射，按版本和 ABI 计算依赖闭包。支持按块取回代码，并用 SHA-256 核对目录中的摘要。可离线解析受支持的 RV32 ELF 对象、解析符号并重定位。代码驻留表记录映射和引用，仍有引用的代码单元不可淘汰。

主要接口为 [catalog.h](include/willos/wcode/catalog.h)、[elf.h](include/willos/wcode/elf.h) 和 [cache.h](include/willos/wcode/cache.h)。生产固件的动态执行映射与取指异常恢复待实机验证。[代码加载设计](../../../docs/code-loading.md)
