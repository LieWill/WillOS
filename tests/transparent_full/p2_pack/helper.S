.section .text,"ax"
.option norvc
.option norelax
.globl helper
.type helper,@function
helper:
slli a0,a0,1
ret
.size helper,.-helper
.globl helper_data
.type helper_data,@function
helper_data:
li t0,1024
bne a1,t0,2f
li t1,0
1:
lw t2,0(a0)
slli t2,t2,1
sw t2,0(a0)
add t1,t1,t2
addi a0,a0,4
addi a1,a1,-1
bnez a1,1b
mv a0,t1
ret
2: li a0,-1
ret
.size helper_data,.-helper_data
.fill (16252-(.-helper))/4,4,0x00000013
