.section .text,"ax"
.option norvc
.option norelax
.globl fifth
.type fifth,@function
fifth:
addi a0,a0,4
ret
.size fifth,.-fifth
.fill (16252-(.-fifth))/4,4,0x00000013
