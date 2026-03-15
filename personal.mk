# 一键仿真 (默认已启用 QEMU_DEBUG，支持增量编译)
qemu: all
	@echo "qemu模拟开始"
	@qemu-system-arm -M olimex-stm32-h405 -kernel $(BUILD_DIR)/$(TARGET).elf -nographic -icount shift=auto,sleep=on

debug: all
	@echo "qemu DEBUG 开始"
	@qemu-system-arm -M olimex-stm32-h405 -kernel $(BUILD_DIR)/$(TARGET).elf -nographic -icount shift=auto,sleep=on -s -S