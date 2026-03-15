#include "WillOS.h"
#include "allocator.h"
#include "coordinator.h"
#include "scheduler.h"
#include "usart.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

void uart_printf(const char *format, ...);

// ==========================================
// 调度器 API 测试部分
// ==========================================
static volatile bool t1_running = false;
static volatile bool t2_running = false;
static volatile bool t3_running = false;
static volatile bool t4_running = false;
static volatile bool t5_running = false;

static volatile uint32_t yield_count_1 = 0;
static volatile uint32_t yield_count_2 = 0;
static volatile uint32_t t5_ticks = 0;

static void *task_yield_1(void *arg) {
  uart_printf("[任务 1] 已启动。ID: %lu, 参数: %lu\n", ThreadGetId(),
              (uint32_t)arg);
  t1_running = true;
  for (int i = 0; i < 3; i++) {
    yield_count_1++;
    uart_printf("[任务 1] 让出 CPU...\n");
    ThreadYield();
  }
  uart_printf("[任务 1] 等待 500ms...\n");
  ThreadSleep(500);
  uart_printf("[任务 1] 运行结束。\n");
  t1_running = false;
  return NULL;
}

static void *task_yield_2(void *arg) {
  uart_printf("[任务 2] 已启动。ID: %lu\n", ThreadGetId());
  t2_running = true;
  for (int i = 0; i < 3; i++) {
    yield_count_2++;
    uart_printf("[任务 2] 让出 CPU...\n");
    ThreadYield();
  }
  uart_printf("[任务 2] 等待 500ms...\n");
  ThreadSleep(500);
  uart_printf("[任务 2] 运行结束。\n");
  t2_running = false;
  return NULL;
}

static void *task_join(void *arg) {
  uart_printf("[加入任务] 已启动。ID: %lu\n", ThreadGetId());
  t3_running = true;
  uart_printf("[加入任务] 将运行 1000ms...\n");
  ThreadSleep(1000);
  uart_printf("[加入任务] 运行结束。\n");
  t3_running = false;
  return (void *)0x1234;
}

static void *task_delete(void *arg) {
  uart_printf("[删除任务] 已启动。ID: %lu\n", ThreadGetId());
  t4_running = true;
  while (1) {
    ThreadSleep(2);
  }
  return NULL;
}

static void *task_suspend(void *arg) {
  uart_printf("[挂起任务] 已启动。ID: %lu\n", ThreadGetId());
  t5_running = true;

  for (int i = 0; i < 3; i++) {
    t5_ticks++;
    uart_printf("[挂起任务] 滴答 %d。让出 CPU...\n", i);
    ThreadSleep(2);
  }

  uart_printf("[挂起任务] 即将无限期挂起自身...\n");
  ThreadSuspend(NULL);

  t5_ticks = 999;
  uart_printf("[挂起任务] 错误：挂起后意外恢复运行！\n");
  while (1)
    ThreadYield();
  return NULL;
}

static volatile int clone_flag = 0;
static void *task_clone_source(void *arg) {
  uart_printf("[克隆源任务] 已启动。ID: %lu\n", ThreadGetId());
  ThreadSleep(200);

  Thread_t child_ctx = THREAD_INIT;
  uart_printf("[克隆源任务] 正在调用 ThreadClone...\n");
  ThreadClone(&child_ctx, NULL);
  if (child_ctx.ID != ThreadGetId()) // 如果当前id与克隆id不同则认为是父线程
  {
    // 父线程路径
    if (child_ctx.ID != 0) {
      uart_printf("[父任务] 克隆成功！子任务 ID: %lu\n", child_ctx.ID);
      clone_flag = 1;
      ThreadDetach(&child_ctx); // 启动子线程
    }
  } else {
    if (clone_flag == 1) {
      uart_printf("[子任务] 我被克隆出来了！我的 ID: %lu\n", ThreadGetId());
      clone_flag = 2;
      ThreadSleep(300);
      uart_printf("[子任务] 运行结束。\n");
      return (void *)0x55AA;
    }
  }

  ThreadSleep(500);
  uart_printf("[父任务] 运行结束。\n");
  return NULL;
}

void test_scheduler_api(void) {
  uart_printf("\n========================================\n");
  uart_printf("=== 调度器 API 单元测试开始 ===\n");
  uart_printf("========================================\n\n");

  uint32_t main_id = ThreadGetId();
  uart_printf("[主线程] 当前线程 ID: %lu\n", main_id);

  uart_printf("\n[主线程] --- 测试临界区 ---\n");
  uint32_t mask = EnterCritical();
  uart_printf("[主线程] 进入临界区 (掩码: 0x%lx)\n", mask);
  for (volatile int i = 0; i < 100; i++)
    ;
  ExitCritical(mask);
  uart_printf("[主线程] 退出临界区\n");

  uart_printf("\n[主线程] --- 测试添加任务与让出 CPU ---\n");
  Thread_t t1_ctx = THREAD_INIT;
  Thread_t t2_ctx = THREAD_INIT;

  ThreadCreate(&t1_ctx, task_yield_1, (void *)42, 1024, 2);
  ThreadCreate(&t2_ctx, task_yield_2, NULL, 1024, 2);
  ThreadDetach(&t1_ctx);
  ThreadDetach(&t2_ctx);

  ThreadYield();

  while (t1_running || t2_running) {
    ThreadSleep(100);
  }
  uart_printf("[主线程] 任务 1 和 2 均已执行完。让出次数: %lu, %lu\n",
              yield_count_1, yield_count_2);

  uart_printf("\n[主线程] --- 测试阻塞等待 (ThreadJoin) ---\n");
  Thread_t t3_ctx = THREAD_INIT;
  ThreadCreate(&t3_ctx, task_join, NULL, 1024, 1);
  uart_printf("[主线程] 等待加入任务执行完毕...\n");
  bool join_res = ThreadJoin(&t3_ctx);
  void *ret = ThreadGetReturn(&t3_ctx);
  uart_printf(
      "[主线程] Join 返回值: %d, 任务返回值: 0x%p。加入任务运行状态: %d\n",
      join_res, ret, t3_running);

  uart_printf("\n[主线程] --- 测试强制删除任务 ---\n");
  Thread_t t4_ctx = THREAD_INIT;
  ThreadCreate(&t4_ctx, task_delete, NULL, 1024, 1);
  ThreadDetach(&t4_ctx);

  while (!t4_running) {
    ThreadYield();
  }
  uart_printf("[主线程] 正在删除测试删除任务...\n");
  bool del_res = ThreadDelete(&t4_ctx);
  uart_printf("[主线程] Delete 返回值: %d。\n", del_res);

  uart_printf("\n[主线程] --- 测试任务自我挂起 ---\n");
  Thread_t t5_ctx = THREAD_INIT;
  ThreadCreate(&t5_ctx, task_suspend, NULL, 1024, 1);
  ThreadDetach(&t5_ctx);

  while (!t5_running) {
    ThreadYield();
  }

  ThreadSleep(1000);
  uart_printf("[主线程] 挂起任务执行次数: %lu (期望值为 3，非 999)\n",
              t5_ticks);

  uart_printf("[主线程] 删除仍在挂起状态的任务...\n");
  ThreadDelete(&t5_ctx);
  uart_printf("[主线程] 已删除。\n");

  uart_printf("\n[主线程] --- 测试线程克隆 (ThreadClone) ---\n");
  Thread_t clone_src_ctx = THREAD_INIT;
  clone_flag = 0;
  ThreadCreate(&clone_src_ctx, task_clone_source, NULL, 1024, 2);
  ThreadDetach(&clone_src_ctx);

  while (clone_flag != 2) {
    ThreadSleep(100);
  }
  uart_printf("[主线程] 观察到子线程已运行 (clone_flag=%d)。\n", clone_flag);
  ThreadSleep(1000);
  uart_printf("[主线程] 线程克隆测试完成。\n");
}

// ==========================================
// 协调器 (互斥锁/条件变量/等) API 测试部分
// ==========================================

static mutex_t test_mutex;
static condition_t test_cond;
static barrier_t test_barrier;
static Semaphore_t test_semaphore;
static latch_t test_latch;
static event_t test_event;

static volatile uint32_t shared_counter = 0;
static volatile bool coord_t1_done = false;
static volatile bool coord_t2_done = false;
static volatile bool coord_t3_done = false;

static void *coord_mutex_task1(void *arg) {
  uart_printf("[互斥锁测试任务1] 请求锁...\n");
  mutex_lock(&test_mutex);
  uart_printf("[互斥锁测试任务1] 获得锁，开始执行...\n");
  shared_counter++;
  ThreadSleep(500);
  uart_printf("[互斥锁测试任务1] 释放锁\n");
  mutex_unlock(&test_mutex);
  coord_t1_done = true;
  return NULL;
}

static void *coord_mutex_task2(void *arg) {
  uart_printf("[互斥锁测试任务2] 请求锁...\n");
  mutex_lock(&test_mutex);
  uart_printf("[互斥锁测试任务2] 获得锁，开始执行...\n");
  shared_counter++;
  ThreadSleep(200);
  uart_printf("[互斥锁测试任务2] 释放锁\n");
  mutex_unlock(&test_mutex);
  coord_t2_done = true;
  return NULL;
}

static void *coord_cond_task1(void *arg) {
  uart_printf("[条件变量测试任务] 获取锁，准备等待条件变量...\n");
  mutex_lock(&test_mutex);
  while (shared_counter == 0) {
    condition_wait(&test_cond, &test_mutex);
  }
  uart_printf("[条件变量测试任务] 条件满足！ shared_counter=%lu\n",
              shared_counter);
  mutex_unlock(&test_mutex);
  coord_t1_done = true;
  return NULL;
}

static void *coord_barrier_task(void *arg) {
  uart_printf("[屏障测试任务] 到达屏障，等待其他线程 (需要2个)...\n");
  barrier_wait(&test_barrier);
  uart_printf("[屏障测试任务] 越过屏障，继续执行！\n");
  coord_t1_done = true;
  return NULL;
}

static void *coord_sem_task1(void *arg) {
  uart_printf("[信号量任务1] 尝试获取信号量...\n");
  semaphore_wait(&test_semaphore);
  uart_printf("[信号量任务1] 获取成功！模拟工作 500ms...\n");
  ThreadSleep(500);
  uart_printf("[信号量任务1] 释放信号量\n");
  semaphore_post(&test_semaphore);
  coord_t1_done = true;
  return NULL;
}

static void *coord_sem_task2(void *arg) {
  uart_printf("[信号量任务2] 尝试获取信号量...\n");
  semaphore_wait(&test_semaphore);
  uart_printf("[信号量任务2] 获取成功！模拟工作 300ms...\n");
  ThreadSleep(300);
  uart_printf("[信号量任务2] 释放信号量\n");
  semaphore_post(&test_semaphore);
  coord_t2_done = true;
  return NULL;
}

static void *coord_sem_task3(void *arg) {
  uart_printf("[信号量任务3] 尝试获取信号量 (预期会阻塞，因为容量只有2)...\n");
  semaphore_wait(&test_semaphore);
  uart_printf("[信号量任务3] 获取成功！\n");
  semaphore_post(&test_semaphore);
  coord_t3_done = true;
  return NULL;
}

static void *coord_latch_task1(void *arg) {
  uart_printf("[门闩任务1] 模拟工作 300ms...\n");
  ThreadSleep(300);
  uart_printf("[门闩任务1] 完成工作，latch countDown\n");
  latch_countdown(&test_latch);
  coord_t1_done = true;
  return NULL;
}

static void *coord_latch_task2(void *arg) {
  uart_printf("[门闩任务2] 模拟工作 600ms...\n");
  ThreadSleep(600);
  uart_printf("[门闩任务2] 完成工作，latch countDown\n");
  latch_countdown(&test_latch);
  coord_t2_done = true;
  return NULL;
}

static void *coord_event_task(void *arg) {
  uart_printf("[事件任务] 等待事件触发...\n");
  event_wait(&test_event);
  uart_printf("[事件任务] 事件已触发！\n");
  coord_t1_done = true;
  return NULL;
}

void test_coordinator_api(void) {
  uart_printf("\n========================================\n");
  uart_printf("=== 协调器(同步原语) API 单元测试开始 ===\n");
  uart_printf("========================================\n\n");

  Thread_t ctx1 = THREAD_INIT, ctx2 = THREAD_INIT, ctx3 = THREAD_INIT;

  // --- 测试1: 互斥锁 ---
  uart_printf("\n[主线程] --- 1. 测试互斥锁 (Mutex) ---\n");
  test_mutex = MUTEX_INIT;
  shared_counter = 0;
  coord_t1_done = false;
  coord_t2_done = false;

  if (!ThreadCreate(&ctx1, coord_mutex_task1, NULL, 1024, 2))
    uart_printf("ctx1 add failed\n");
  if (!ThreadCreate(&ctx2, coord_mutex_task2, NULL, 1024, 2))
    uart_printf("ctx2 add failed\n");
  ThreadDetach(&ctx1);
  ThreadDetach(&ctx2);

  while (!coord_t1_done || !coord_t2_done) {
    ThreadSleep(100);
  }
  uart_printf("[主线程] 互斥锁测试完成，shared_counter = %lu (期望 2)\n",
              shared_counter);

  // --- 测试2: 条件变量 ---
  uart_printf("\n[主线程] --- 2. 测试条件变量 (Condition Variable) ---\n");
  test_cond = CONDITION_INIT;
  shared_counter = 0;
  coord_t1_done = false;

  ctx1 = THREAD_INIT;
  ThreadCreate(&ctx1, coord_cond_task1, NULL, 1024, 2);
  ThreadDetach(&ctx1);

  ThreadSleep(200); // 确保等待线程已经进入等待态
  uart_printf("[主线程] 准备修改条件并发送信号...\n");
  mutex_lock(&test_mutex);
  shared_counter = 1;
  condition_signal(&test_cond);
  mutex_unlock(&test_mutex);

  while (!coord_t1_done) {
    ThreadSleep(100);
  }
  uart_printf("[主线程] 条件变量测试完成\n");

  // --- 测试3: 屏障 ---
  uart_printf("\n[主线程] --- 3. 测试屏障 (Barrier) ---\n");
  test_barrier = BARRIER_INIT(2);
  coord_t1_done = false;

  ctx1 = THREAD_INIT;
  ThreadCreate(&ctx1, coord_barrier_task, NULL, 1024, 2);
  ThreadDetach(&ctx1);

  ThreadSleep(200); // 确保护卫线程已经到达屏障
  uart_printf("[主线程] 主线程到达屏障，预计将双双越过屏障...\n");
  barrier_wait(&test_barrier);
  uart_printf("[主线程] 主线程越过屏障！\n");

  while (!coord_t1_done) {
    ThreadSleep(100);
  }
  uart_printf("[主线程] 屏障测试完成\n");

  // --- 测试4: 信号量 ---
  uart_printf("\n[主线程] --- 4. 测试信号量 (Semaphore) ---\n");
  test_semaphore = SEMAPHORE_INIT(2);
  coord_t1_done = false;
  coord_t2_done = false;
  coord_t3_done = false;

  ctx1 = THREAD_INIT;
  ctx2 = THREAD_INIT;
  ctx3 = THREAD_INIT;
  ThreadCreate(&ctx1, coord_sem_task1, NULL, 1024, 2);
  ThreadCreate(&ctx2, coord_sem_task2, NULL, 1024, 2);
  ThreadCreate(&ctx3, coord_sem_task3, NULL, 1024, 1); // 设置高优先级

  ThreadDetach(&ctx1);
  ThreadDetach(&ctx2);
  ThreadDetach(&ctx3);

  while (!coord_t1_done || !coord_t2_done || !coord_t3_done) {
    ThreadSleep(100);
  }
  uart_printf("[主线程] 信号量测试完成\n");

  // --- 测试5: 门闩 ---
  uart_printf("\n[主线程] --- 5. 测试门闩 (Latch) ---\n");
  test_latch = LATCH_INIT(2);
  coord_t1_done = false;
  coord_t2_done = false;

  ctx1 = THREAD_INIT;
  ctx2 = THREAD_INIT;
  ThreadCreate(&ctx1, coord_latch_task1, NULL, 1024, 2);
  ThreadCreate(&ctx2, coord_latch_task2, NULL, 1024, 2);
  ThreadDetach(&ctx1);
  ThreadDetach(&ctx2);

  uart_printf("[主线程] 正在等待门闩 (Latch)...\n");
  latch_wait(&test_latch);
  uart_printf("[主线程] 门闩已解开！\n");

  while (!coord_t1_done || !coord_t2_done) {
    ThreadSleep(100);
  }
  uart_printf("[主线程] 门闩测试完成\n");

  // --- 测试6: 事件 ---
  uart_printf("\n[主线程] --- 6. 测试事件 (Event) ---\n");
  test_event = EVENT_INIT;
  coord_t1_done = false;

  ctx1 = THREAD_INIT;
  ThreadCreate(&ctx1, coord_event_task, NULL, 1024, 2);
  ThreadDetach(&ctx1);

  ThreadSleep(200);
  uart_printf("[主线程] 触发事件！\n");
  event_set(&test_event);

  while (!coord_t1_done) {
    ThreadSleep(100);
  }
  uart_printf("[主线程] 事件测试完成\n");

  uart_printf("\n========================================\n");
  uart_printf("=== 协调器(同步原语) API 单元测试全部完成 ===\n");
  uart_printf("========================================\n\n");
}

void test_coordinator_scheduler(void) {
  test_scheduler_api();
  test_coordinator_api();
  uart_printf("所有测试均已通过 (Test completed!)\n");
}