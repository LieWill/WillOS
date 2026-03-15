/**
 * @file WillOS.h
 * @brief WillOS 操作系统核心配置文件
 *
 * 本文件定义了 WillOS 操作系统的内核全局配置参数。
 */
#ifndef __WILLOS_H__
#define __WILLOS_H__

// 主线程的优先级
#define MAIN_TASK_PARORITY 10
// （MSP）中断处理函数的栈大小
#define ISR_STACK_SIZE 1024
// 是否开启CPU占用率检测
#define CPU_USAGE_DETECTION 0

#endif