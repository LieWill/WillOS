.section .text,"ax"
.option norvc
.option norelax
.globl fourth
.type fourth,@function
fourth:
addi a0,a0,3
ret
.size fourth,.-fourth
.fill (16252-(.-fourth))/4,4,0x00000013
