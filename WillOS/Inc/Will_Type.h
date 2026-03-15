/**
 * @file Will_Type.h
 * @brief WillOS 操作系统核心类型定义
 *
 * 本文件定义了 WillOS 操作系统内部使用的核心数据结构，主要包括任务控制块（TCB）。
 * 这些定义主要供内核内部逻辑使用。
 */
#ifndef __WILL_TYPE_H__
#define __WILL_TYPE_H__

#include <stdbool.h>
#include <stdint.h>

// 任务控制块
typedef struct TaskControlBlock {
  void *StackPointer;                 // 线程栈顶指针
  void *StackBasePinter;              // 线程栈基底指针
  uint32_t StackSize;                 // 线程栈总大小
  uint32_t ID;                        // 线程ID
  uint32_t priority;                  // 线程优先级
  uint32_t SleepUntil;                // 线程睡眠到的时间
  void *mutex;                        // 挂起线程的锁
  void **return_val;                  // 返回值的地址
  struct TaskControlBlock *suspended; // 线程挂起队列
  struct TaskControlBlock *next;      // 下一个任务控制块
  struct TaskControlBlock *prev;      // 上一个任务控制块
} TCB_Ring_t;                         // 任务控制块环形链表

/**
 * @brief 获取当前线程的任务控制块
 *
 * @return TCB_Ring_t* 当前线程的任务控制块指针
 */
TCB_Ring_t *SchedulerGetCurrent_TCB();
void Scheduler_Suspend(TCB_Ring_t *tcb);
bool Scheduler_Detach(TCB_Ring_t *tcb);
bool Scheduler_Join(TCB_Ring_t *tcb);
bool Scheduler_Delete(TCB_Ring_t *tcb);
void Scheduler_SetPriority(TCB_Ring_t *tcb, uint32_t priority);
uint32_t Scheduler_GetPriority(TCB_Ring_t *tcb);

#endif