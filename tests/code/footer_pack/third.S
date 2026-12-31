.section .text,"ax"
.option norvc
.option norelax
.globl third
.type third,@function
third:
addi a0,a0,2
ret
.size third,.-third
.fill (16252-(.-third))/4,4,0x00000013
