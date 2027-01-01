.section .text,"ax"
.option norvc
.option norelax
.globl entry
.type entry,@function
entry:
addi sp,sp,-16
sw ra,12(sp)
call helper
lw ra,12(sp)
addi sp,sp,16
addi a0,a0,1
ret
.size entry,.-entry
.globl entry_data
.type entry_data,@function
entry_data:
li t0,1024
bne a1,t0,1f
addi sp,sp,-16
sw ra,12(sp)
call helper_data
lw ra,12(sp)
addi sp,sp,16
ret
1: li a0,-1
ret
.size entry_data,.-entry_data
.fill (16252-(.-entry))/4,4,0x00000013
