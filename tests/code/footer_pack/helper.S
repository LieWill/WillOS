.section .text,"ax"
.option norvc
.option norelax
.globl helper
.type helper,@function
helper:
slli a0,a0,1
ret
.size helper,.-helper
.fill (16252-(.-helper))/4,4,0x00000013
