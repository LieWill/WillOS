.syntax unified
.cpu cortex-m4
.fpu fpv4-sp-d16
.thumb

.data
.global _first_task_sp
_first_task_sp:
    .word 0

.text

@ 触发 PendSV 异常中断
.global os_yield
.type os_yield, %function
os_yield:
    LDR R0, =0xE000ED04   @ ICSR 地址
    LDR R1, =0x10000000   @ PendSV Set 位
    STR R1, [R0]          @ 触发异常
    DSB                   @ 确保指令执行完
    ISB
    BX  LR                @ 返回

@ 将 main 从 MSP 切换到 PSP，重置 MSP 为独立的中断栈（由 R0 传入）
@ 必须在纯汇编中完成，C 编译器无法感知栈指针变更
.global switch_msp_to_psp
.type switch_msp_to_psp, %function
switch_msp_to_psp:
    @ Enable FPU (CP10 and CP11)
    LDR R1, =0xE000ED88
    LDR R2, [R1]
    ORR R2, R2, #(0xF << 20)
    STR R2, [R1]
    DSB
    ISB

    MRS R1, MSP            @ 获取当前 MSP
    MSR PSP, R1            @ PSP = MSP（main 的栈保持不変）
    MOV R1, #2
    MSR CONTROL, R1        @ CONTROL.SPSEL = 1，切换到 PSP
    ISB
    MSR MSP, R0            @ R0 包含传入的全新的中断栈顶地址
    BX  LR                 @ 返回（现在在 PSP 上运行）

@ PendSV 上下文切换 - 直接作为异常处理程序
.global PendSV_Handler
.type PendSV_Handler, %function
PendSV_Handler:
    @ 从 PSP 获取当前任务的栈指针
    MRS R0, PSP
    
    @ 检查 EXC_RETURN (LR) 的第 4 位以判断是否使用了 FPU
    TST LR, #0x10
    IT EQ
    VSTMDBEQ R0!, {S16-S31} @ 如果使用了 FPU，保存 S16-S31
    
    @ 保存 R4-R11 和 EXC_RETURN 到当前任务栈
    STMDB R0!, {R4-R11, LR}
    
    @ 保存更新后的栈指针到当前 TCB
    LDR R1, =current_tcb
    LDR R2, [R1]
    STR R0, [R2]
    
    @ 调用 C 函数进行任务切换
    PUSH {R3, LR}
    BL ThreadSwitchContext
    POP {R3, LR}
    
    @ 获取新任务的栈指针
    LDR R0, =current_tcb
    LDR R1, [R0]
    LDR R0, [R1]
    
    @ 恢复 R4-R11 和 EXC_RETURN
    LDMIA R0!, {R4-R11, LR}
    
    @ 根据 EXC_RETURN 恢复 S16-S31
    TST LR, #0x10
    IT EQ
    VLDMIAEQ R0!, {S16-S31}
    
    @ 更新 PSP 为新任务的栈指针
    MSR PSP, R0
    
    @ 返回 (使用 EXC_RETURN)
    BX LR

@ 启动第一个任务（通过 SVC 进入 Handler 模式）
@ 参数: R0 = 任务栈指针
.global start_first_task
.type start_first_task, %function
start_first_task:
    @ 保存参数供 SVC_Handler 使用
    LDR R1, =_first_task_sp
    STR R0, [R1]
    @ 触发 SVC
    SVC #0
    @ 不会返回
    B .

@ SVC Handler - 启动第一个任务
.global SVC_Handler  
.type SVC_Handler, %function
SVC_Handler:
    @ 获取任务栈指针
    LDR R0, =_first_task_sp
    LDR R0, [R0]
    
    @ 恢复 R4-R11 和 EXC_RETURN
    LDMIA R0!, {R4-R11, LR}
    
    @ 设置 PSP
    MSR PSP, R0
    
    @ 设置 CONTROL 使用 PSP
    MOV R0, #2
    MSR CONTROL, R0
    ISB
    
    @ 使用 EXC_RETURN 返回
    BX LR

.end