/**
 * @file scheduler.h
 * @brief WillOS 核心调度器接口
 *
 * 本文件定义了 WillOS 任务调度系统的公开接口，包括任务的创建、控制和状态查询。
 */
#ifndef __SCHEDULER_H__
#define __SCHEDULER_H__

#include <stdbool.h>
#include <stdint.h>

#include "WillOS.h"

/**
 * @brief 线程上下文结构
 */
typedef struct {
  uint32_t ID;      // 线程ID
  void *return_val; // 返回值
} Thread_t;

#define THREAD_INIT (Thread_t){0}

/**
 * @brief 线程函数类型定义
 */
typedef void *(*TreadFunction_t)(void *pvParameters);

/**
 * @brief 创建新的线程
 *
 * @param thread 线程上下文指针
 * @param task 线程函数
 * @param ptr 线程函数参数
 * @param StackSize 线程栈大小
 * @param Priority 线程优先级
 * @return bool 创建成功返回true，失败返回false
 */
bool ThreadCreate(Thread_t *thread, TreadFunction_t task, void *ptr,
                  uint32_t StackSize, uint32_t Priority);

/**
 * @brief 分离线程
 *
 * @param thread 线程上下文指针
 * @return bool 分离成功返回true，失败返回false
 */
bool ThreadDetach(Thread_t *thread);

/**
 * @brief 等待线程结束
 *
 * @param thread 线程上下文指针
 * @return bool 等待成功返回true，失败返回false
 */
bool ThreadJoin(Thread_t *thread);

/**
 * @brief 删除线程
 *
 * @param thread 线程上下文指针
 * @return bool 删除成功返回true，失败返回false
 */
bool ThreadDelete(Thread_t *thread);

/**
 * @brief 线程拷贝，复制一个堆栈大小，上下文完全相同的线程
 *
 * @param res 拷贝出的线程
 * @param target 拷贝对象
 * @return bool 复制成功返回true，失败返回false
 */
bool ThreadClone(Thread_t *res, Thread_t *target);

/**
 * @brief 等待线程返回，并捕获返回值
 *
 * @param thread 线程上下文指针
 * @return void* 线程的返回值
 */
void *ThreadGetReturn(Thread_t *thread);

/**
 * @brief 获取当前线程ID
 *
 * @return uint32_t 当前线程ID
 */
uint32_t ThreadGetId();

/**
 * @brief 让出CPU使用权
 */
void ThreadYield();

/**
 * @brief 线程休眠指定时间
 *
 * @param ms 休眠时间（毫秒）
 */
void ThreadSleep(uint32_t ms);

/**
 * @brief 挂起指定线程
 *
 * @param thread 线程上下文指针
 */
void ThreadSuspend(Thread_t *thread);

/**
 * @brief 设置指定线程的优先级
 *
 * @param thread    指定的线程，NULL为当前运行线程
 * @param priority  需要设置的优先级
 */
void ThreadSetPriority(Thread_t *thread, uint32_t priority);

/**
 * @brief 获取指定线程的优先级
 *
 * @param thread    指定的线程，NULL为当前运行线程
 */
uint32_t ThreadGetPriority(Thread_t *thread);

#if (CPU_USAGE_DETECTION == 1)
float Thread_Usage();
#endif

#endif