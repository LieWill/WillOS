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
.fill (16252-(.-entry))/4,4,0x00000013
