/**
 * @file coordinator.h
 * @brief WillOS 同步原语协调器头文件
 *
 * 本文件定义了 WillOS 操作系统的同步原语，包括临界区、互斥锁、条件变量、屏障、门闩、信号量和事件等。
 *
 * @par 主要功能
 * | 功能 | 描述 |
 * |------|------|
 * | 临界区管理 | 提供进入和退出临界区的原子操作 |
 * | 互斥锁 | 提供线程间互斥访问共享资源的机制 |
 * | 条件变量 | 提供线程间的条件等待与通知机制 |
 * | 屏障 | 提供多个线程同步的机制 |
 * | 门闩 | 提供基于计数的线程同步机制 |
 * | 信号量 | 提供经典的资源计数同步机制 |
 * | 事件 | 提供灵活的任务间事件通知机制 |
 */
#ifndef __COORDINATOR_H__
#define __COORDINATOR_H__

#include <stdbool.h>
#include <stdint.h>

// 临界区

/**
 * @brief 进入临界区
 *
 * 禁用中断并返回之前的中断状态。
 *
 * @return uint32_t 之前的中断状态
 */
static inline uint32_t EnterCritical(void) {
  uint32_t result;
  __asm__ volatile("mrs %0, primask\n"
                   "cpsid i"
                   : "=r"(result)::"memory");
  return result;
}

/**
 * @brief 退出临界区
 *
 * 恢复之前的中断状态。
 *
 * @param priMask 之前的中断状态
 */
static inline void ExitCritical(uint32_t priMask) {
  __asm__ volatile("msr primask, %0" ::"r"(priMask) : "memory");
}

// 互斥锁

/**
 * @brief 互斥锁结构
 */
typedef struct {
  void *getter;      // 锁的获取者
  void *owner;       // 锁的拥有者
  uint32_t priority; // 锁优先级
} mutex_t;

/**
 * @brief 互斥锁初始化宏
 */
#define MUTEX_INIT (mutex_t){.getter = NULL, .owner = NULL, .priority = UINT32_MAX}

/**
 * @brief 获取互斥锁
 *
 * 如果锁已被占用，则阻塞等待。
 *
 * @param m 互斥锁指针
 */
void mutex_lock(mutex_t *m);

/**
 * @brief 超时获取互斥锁
 *
 * 如果锁已被占用，则阻塞等待指定时间。
 *
 * @param m 互斥锁指针
 * @param timeout 超时时间（毫秒）
 * @return bool 成功获取锁返回true，超时返回false
 */
bool mutex_timelock(mutex_t *m, uint32_t timeout);

/**
 * @brief 尝试获取互斥锁（非阻塞）
 *
 * 如果锁已被占用，立即返回false。
 *
 * @param m 互斥锁指针
 * @return bool 成功获取锁返回true，失败返回false
 */
bool mutex_trylock(mutex_t *m);

/**
 * @brief 释放互斥锁
 *
 * @param m 互斥锁指针
 */
void mutex_unlock(mutex_t *m);

// 条件变量

/**
 * @brief 条件变量结构
 */
typedef struct {
  void *wait; // 等待队列
} condition_t;

/**
 * @brief 条件变量初始化宏
 */
#define CONDITION_INIT (condition_t){0}

/**
 * @brief 等待条件变量
 *
 * 释放互斥锁并等待条件变量被唤醒，唤醒后重新获取互斥锁。
 *
 * @param c 条件变量指针
 * @param m 互斥锁指针
 */
void condition_wait(condition_t *c, mutex_t *m);

/**
 * @brief 超时等待条件变量
 *
 * 释放互斥锁并等待条件变量被唤醒，唤醒后重新获取互斥锁。
 *
 * @param c 条件变量指针
 * @param m 互斥锁指针
 * @param timeout 超时时间（毫秒）
 * @return bool 成功被唤醒返回true，超时返回false
 */
bool condition_timewait(condition_t *c, mutex_t *m, uint32_t timeout);

/**
 * @brief 唤醒一个等待条件变量的线程
 *
 * @param c 条件变量指针
 */
void condition_signal(condition_t *c);

/**
 * @brief 唤醒所有等待条件变量的线程
 *
 * @param c 条件变量指针
 */
void condition_broadcast(condition_t *c);

// 屏障

/**
 * @brief 屏障结构
 */
typedef struct {
  condition_t cond;    // 条件变量
  uint32_t waiter_num; // 等待线程数
} barrier_t;

/**
 * @brief 屏障初始化宏
 *
 * @param num 等待线程数
 */
#define BARRIER_INIT(num)                                                      \
  (barrier_t) { .cond = {0}, .waiter_num = num }

/**
 * @brief 等待屏障
 *
 * 等待指定数量的线程到达屏障。
 *
 * @param b 屏障指针
 */
void barrier_wait(barrier_t *b);

/**
 * @brief 超时等待屏障
 *
 * 等待指定数量的线程到达屏障，超时返回。
 *
 * @param b 屏障指针
 * @param timeout 超时时间（毫秒）
 * @return bool 成功到达屏障返回true，超时返回false
 */
bool barrier_timewait(barrier_t *b, uint32_t timeout);

// 门闩

/**
 * @brief 门闩结构
 */
typedef struct {
  condition_t cond;     // 条件变量
  uint32_t num_to_wait; // 等待计数
} latch_t;

/**
 * @brief 门闩初始化宏
 *
 * @param num 等待计数
 */
#define LATCH_INIT(num)                                                        \
  (latch_t) { .cond = {0}, .num_to_wait = num }

/**
 * @brief 等待门闩计数减为0
 *
 * @param latch 门闩指针
 */
void latch_wait(latch_t *latch);

/**
 * @brief 超时等待门闩计数减为0
 *
 * @param latch 门闩指针
 * @param timeout 超时时间（毫秒）
 * @return bool 计数减为0返回true，超时返回false
 */
bool latch_timewait(latch_t *latch, uint32_t timeout);

/**
 * @brief 门闩计数减1
 *
 * @param latch 门闩指针
 */
void latch_countdown(latch_t *latch);

/**
 * @brief 尝试等待门闩（非阻塞）
 *
 * @param latch 门闩指针
 * @return bool 计数已为0返回true，否则返回false
 */
bool latch_trywait(latch_t *latch);

// 信号量

/**
 * @brief 信号量结构
 */
typedef struct {
  condition_t cond;  // 条件变量
  uint32_t capacity; // 容量
  uint32_t count;    // 计数
} Semaphore_t;

/**
 * @brief 信号量初始化宏
 *
 * @param num 信号量初始值
 */
#define SEMAPHORE_INIT(num)                                                    \
  (Semaphore_t) { .cond = {0}, .capacity = num, .count = num }

/**
 * @brief 等待信号量
 *
 * 计数减1，若为0则阻塞。
 *
 * @param sem 信号量指针
 */
void semaphore_wait(Semaphore_t *sem);

/**
 * @brief 释放信号量
 *
 * 计数加1，唤醒等待线程。
 *
 * @param sem 信号量指针
 */
void semaphore_post(Semaphore_t *sem);

/**
 * @brief 尝试等待信号量（非阻塞）
 *
 * @param sem 信号量指针
 * @return bool 成功获取信号量返回true，失败返回false
 */
bool semaphore_trywait(Semaphore_t *sem);

/**
 * @brief 超时等待信号量
 *
 * @param sem 信号量指针
 * @param timeout 超时时间（毫秒）
 * @return bool 成功获取信号量返回true，超时返回false
 */
bool semaphore_timewait(Semaphore_t *sem, uint32_t timeout);

// 事件

/**
 * @brief 事件结构
 */
typedef struct {
  condition_t cond; // 条件变量
  bool state;       // 事件状态
} event_t;

/**
 * @brief 事件初始化宏
 */
#define EVENT_INIT                                                             \
  (event_t) { .cond = {0}, .state = false }

/**
 * @brief 等待事件触发
 *
 * @param event 事件指针
 */
void event_wait(event_t *event);

/**
 * @brief 触发事件
 *
 * @param event 事件指针
 */
void event_set(event_t *event);

/**
 * @brief 重置事件
 *
 * @param event 事件指针
 */
void event_reset(event_t *event);

/**
 * @brief 尝试等待事件（非阻塞）
 *
 * @param event 事件指针
 * @return bool 事件已触发返回true，否则返回false
 */
bool event_trywait(event_t *event);

/**
 * @brief 超时等待事件
 *
 * @param event 事件指针
 * @param timeout 超时时间（毫秒）
 * @return bool 事件触发返回true，超时返回false
 */
bool event_timewait(event_t *event, uint32_t timeout);

#endif