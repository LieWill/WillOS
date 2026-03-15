# =============================================================================
# RTOS Makefile Include
# 简单 RTOS for Cortex-M3
# =============================================================================

# RTOS 源文件目录
RTOS_DIR = WillOS

# RTOS C 源文件
RTOS_C_SOURCES = $(wildcard $(RTOS_DIR)/Src/*.c)

# RTOS 汇编源文件 (.s 使用 GNU 汇编语法)
RTOS_ASM_SOURCES = $(RTOS_DIR)/Src/contex.s

# RTOS 头文件包含路径
RTOS_C_INCLUDES = -I$(RTOS_DIR)/Inc

# =============================================================================
# 将 RTOS 文件添加到构建系统
# =============================================================================

# 添加 C 源文件
C_SOURCES += $(RTOS_C_SOURCES)

# 添加汇编源文件
ASM_SOURCES += $(RTOS_ASM_SOURCES)

# 添加头文件路径
C_INCLUDES += $(RTOS_C_INCLUDES)