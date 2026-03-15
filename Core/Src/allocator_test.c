/**
 * @file allocator_test.c
 * @brief 内存分配器测试模块
 */

#include "allocator_test.h"
#include "allocator.h"
#include "stm32f4xx_hal.h"
#include "stm32f4xx_hal_uart.h"
#include "usart.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* 测试配置 */
#define TEST_BLOCK_NUM 1000
#define TEST_BLOCK_SIZE 10
#define PERF_ITERATIONS 100

/* 测试用的块数组 */
static uint8_t *test_blocks[TEST_BLOCK_NUM];

/* 打印函数 */
static void test_printf(const char *format, ...) {
  char buff[80];
  va_list ap;
  va_start(ap, format);
  uint16_t len = vsnprintf(buff, sizeof(buff), format, ap);
  HAL_UART_Transmit(&huart1, (uint8_t *)buff, len, 100);
  va_end(ap);
}

/* ==================== 功能测试 ==================== */

/**
 * @brief 测试1: 大量分配然后释放
 */
static bool test_alloc_and_free(void) {
  test_printf("\n[测试 1] 分配与释放\n");
  bool pass = true;
  int allocated_count = 0;

  // 分配
  for (int i = 0; i < TEST_BLOCK_NUM; i++) {
    test_blocks[i] = kmalloc(TEST_BLOCK_SIZE);
    if (test_blocks[i] == NULL) {
      test_printf("  在块 %d 处停止（内存不足）\n", i);
      break;
    }
    allocated_count++;
    // 写入测试数据
    for (int j = 0; j < TEST_BLOCK_SIZE; j++)
      test_blocks[i][j] = (uint8_t)(i + j);
  }
  test_printf("  已分配 %d 个块\n", allocated_count);

  // 验证数据
  for (int i = 0; i < allocated_count; i++) {
    for (int j = 0; j < TEST_BLOCK_SIZE; j++) {
      if (test_blocks[i][j] != (uint8_t)(i + j)) {
        test_printf("  数据损坏在 [%d][%d]\n", i, j);
        pass = false;
        break;
      }
    }
  }

  // 释放
  for (int i = 0; i < allocated_count; i++) {
    if (!kfree(test_blocks[i])) {
      test_printf("  块 %d 释放失败\n", i);
      pass = false;
    }
    test_blocks[i] = NULL;
  }

  size_t alloc_after = getAllocatedBytes();
  test_printf("  释放后 - 空闲:%u, 已分配:%u\n", getRemainingBytes(),
              alloc_after);
  pass = pass && (alloc_after == 0);
  test_printf("  测试 1: %s\n", pass ? "通过" : "失败");
  return pass;
}

/**
 * @brief 测试2: 逆序释放
 */
static bool test_reverse_free(void) {
  test_printf("\n[测试 2] 逆序释放\n");
  bool pass = true;
  int allocated_count = 0;

  // 分配
  for (int i = 0; i < TEST_BLOCK_NUM; i++) {
    test_blocks[i] = kmalloc(TEST_BLOCK_SIZE);
    if (test_blocks[i] == NULL)
      break;
    allocated_count++;
  }
  test_printf("  已分配 %d 个块\n", allocated_count);

  // 逆序释放
  for (int i = allocated_count - 1; i >= 0; i--) {
    if (!kfree(test_blocks[i])) {
      test_printf("  块 %d 释放失败\n", i);
      pass = false;
    }
    test_blocks[i] = NULL;
  }

  size_t alloc_after = getAllocatedBytes();
  pass = pass && (alloc_after == 0);
  test_printf("  空闲:%u, 已分配:%u\n", getRemainingBytes(), alloc_after);
  test_printf("  测试 2: %s\n", pass ? "通过" : "失败");
  return pass;
}

/**
 * @brief 测试3: 碎片化测试
 */
static bool test_fragmentation(void) {
  test_printf("\n[测试 3] 内存碎片化测试\n");
  bool pass = true;
  int allocated_count = 0;

  // 分配所有
  for (int i = 0; i < TEST_BLOCK_NUM; i++) {
    test_blocks[i] = kmalloc(TEST_BLOCK_SIZE);
    if (test_blocks[i] == NULL)
      break;
    allocated_count++;
  }
  test_printf("  已分配 %d 个块\n", allocated_count);

  // 释放偶数块
  int freed = 0;
  for (int i = 0; i < allocated_count; i += 2) {
    if (test_blocks[i] && kfree(test_blocks[i]))
      freed++;
    test_blocks[i] = NULL;
  }
  test_printf("  已释放 %d 个偶数块\n", freed);
  test_printf("  空闲:%u, 空闲块数:%u\n", getRemainingBytes(),
              getIdleBlockCount());

  // 重新分配偶数块
  int realloc_ok = 0;
  for (int i = 0; i < allocated_count; i += 2) {
    test_blocks[i] = kmalloc(TEST_BLOCK_SIZE);
    if (test_blocks[i] != NULL)
      realloc_ok++;
  }
  test_printf("  重新分配 %d/%d 个块\n", realloc_ok, freed);
  if (realloc_ok != freed)
    pass = false;

  // 释放所有
  for (int i = 0; i < allocated_count; i++) {
    if (test_blocks[i])
      kfree(test_blocks[i]);
    test_blocks[i] = NULL;
  }

  size_t alloc_after = getAllocatedBytes();
  pass = pass && (alloc_after == 0);
  test_printf("  测试 3: %s\n", pass ? "通过" : "失败");
  return pass;
}

/**
 * @brief 测试4: 双重释放检测
 */
static bool test_double_free(void) {
  test_printf("\n[测试 4] 双重释放检测\n");

  uint8_t *ptr = kmalloc(16);
  bool first = kfree(ptr);
  bool second = kfree(ptr);

  bool pass = first && !second;
  test_printf("  第一次:%s, 第二次:%s\n", first ? "成功" : "失败",
              second ? "成功" : "失败");
  test_printf("  测试 4: %s\n", pass ? "通过" : "失败");
  return pass;
}

/**
 * @brief 测试5: krealloc 测试
 */
static bool test_krealloc(void) {
  test_printf("\n[测试 5] 内存重新分配\n");
  bool pass = true;

  // 分配并写入数据
  uint8_t *ptr = kmalloc(8);
  if (!ptr) {
    test_printf("  分配失败\n");
    return false;
  }
  for (int i = 0; i < 8; i++)
    ptr[i] = 0xA0 + i;

  // 扩大
  uint8_t *new_ptr = krealloc(ptr, 32);
  if (!new_ptr) {
    test_printf("  扩大失败\n");
    pass = false;
  } else {
    for (int i = 0; i < 8; i++) {
      if (new_ptr[i] != (uint8_t)(0xA0 + i)) {
        test_printf("  扩大后数据损坏\n");
        pass = false;
        break;
      }
    }
    ptr = new_ptr;
  }

  // 缩小
  if (pass) {
    new_ptr = krealloc(ptr, 4);
    if (!new_ptr) {
      test_printf("  缩小失败\n");
      pass = false;
    } else {
      for (int i = 0; i < 4; i++) {
        if (new_ptr[i] != (uint8_t)(0xA0 + i)) {
          test_printf("  缩小后数据损坏\n");
          pass = false;
          break;
        }
      }
      ptr = new_ptr;
    }
  }

  // krealloc(ptr, 0) = free
  if (pass) {
    new_ptr = krealloc(ptr, 0);
    if (new_ptr != NULL) {
      test_printf("  krealloc(0) 应该返回 NULL\n");
      pass = false;
    }
  }

  test_printf("  测试 5: %s\n", pass ? "通过" : "失败");
  return pass;
}

/* ==================== 性能测试 ==================== */

/* 简单的伪随机数生成器 (LCG) */
static uint32_t rand_seed = 12345;
static uint32_t simple_rand(void) {
  rand_seed = rand_seed * 1103515245 + 12345;
  return (rand_seed >> 16) & 0x7FFF;
}

static uint32_t rand_range(uint32_t min, uint32_t max) {
  return min + (simple_rand() % (max - min + 1));
}

void kalloc_run_perf_test(void) {
  test_printf("\n========== 性能测试 ==========\n");

  uint32_t start, end;

  // 重置随机种子
  rand_seed = HAL_GetTick() ^ 0xDEADBEEF;

  // 测试1: 固定大小 malloc 性能
  test_printf("\n[性能测试 1] 固定大小分配 %d次 x %d块 x %d字节\n",
              PERF_ITERATIONS, TEST_BLOCK_NUM, TEST_BLOCK_SIZE);
  start = HAL_GetTick();
  for (int iter = 0; iter < PERF_ITERATIONS; iter++) {
    for (int i = 0; i < TEST_BLOCK_NUM; i++) {
      test_blocks[i] = kmalloc(TEST_BLOCK_SIZE);
    }
    for (int i = 0; i < TEST_BLOCK_NUM; i++) {
      if (test_blocks[i])
        kfree(test_blocks[i]);
      test_blocks[i] = NULL;
    }
    HAL_UART_Transmit(&huart1, (uint8_t *)"-", 1, 10);
  }
  end = HAL_GetTick();
  test_printf("\n  总时间: %lu ms\n", end - start);
  test_printf("  平均每次分配+释放: %lu us\n",
              (end - start) * 1000 / (PERF_ITERATIONS * TEST_BLOCK_NUM * 2));

  // 测试2: 随机大小分配 (4-200 bytes)
  test_printf("\n[性能测试 2] 随机大小分配 (4-200 字节)\n");
  int random_alloc_count = 50;
  start = HAL_GetTick();
  for (int iter = 0; iter < PERF_ITERATIONS; iter++) {
    // 随机大小分配
    for (int i = 0; i < random_alloc_count; i++) {
      size_t size = rand_range(4, 200);
      test_blocks[i] = kmalloc(size);
    }
    // 顺序释放
    for (int i = 0; i < random_alloc_count; i++) {
      if (test_blocks[i])
        kfree(test_blocks[i]);
      test_blocks[i] = NULL;
    }
  }
  end = HAL_GetTick();
  test_printf("  总时间: %lu ms (%d 次迭代 x %d 个块)\n", end - start,
              PERF_ITERATIONS, random_alloc_count);
  test_printf("  平均每次分配+释放: %lu us\n",
              (end - start) * 1000 /
                  (PERF_ITERATIONS * random_alloc_count * 2));

  // 测试3: 随机顺序释放
  test_printf("\n[性能测试 3] 随机顺序释放\n");
  start = HAL_GetTick();
  for (int iter = 0; iter < PERF_ITERATIONS; iter++) {
    // 分配
    int count = 0;
    for (int i = 0; i < random_alloc_count; i++) {
      test_blocks[i] = kmalloc(rand_range(4, 100));
      if (test_blocks[i])
        count++;
    }

    // 随机顺序释放 (Fisher-Yates shuffle 思想)
    int remaining = count;
    while (remaining > 0) {
      int idx = rand_range(0, random_alloc_count - 1);
      if (test_blocks[idx] != NULL) {
        kfree(test_blocks[idx]);
        test_blocks[idx] = NULL;
        remaining--;
      }
    }
  }
  end = HAL_GetTick();
  test_printf("  总时间: %lu ms\n", end - start);
  test_printf("  平均每次迭代: %lu us\n",
              (end - start) * 1000 / PERF_ITERATIONS);

  // 清理 Perf 3 可能的残留
  for (int i = 0; i < TEST_BLOCK_NUM; i++) {
    if (test_blocks[i]) {
      kfree(test_blocks[i]);
      test_blocks[i] = NULL;
    }
  }

  // 测试4: 随机 realloc
  test_printf("\n[性能测试 4] 随机重新分配\n");
  start = HAL_GetTick();
  for (int iter = 0; iter < PERF_ITERATIONS; iter++) {
    uint8_t *p = kmalloc(rand_range(4, 50));
    if (p) {
      // 随机扩大/缩小 3-5 次
      int realloc_count = rand_range(3, 5);
      for (int r = 0; r < realloc_count; r++) {
        size_t new_size = rand_range(4, 200);
        uint8_t *new_p = krealloc(p, new_size);
        if (new_p) {
          p = new_p;
        } else {
          // krealloc 失败，释放原指针并退出
          kfree(p);
          p = NULL;
          break;
        }
      }
      if (p)
        krealloc(p, 0); // free
    }
  }
  end = HAL_GetTick();
  test_printf("  总时间: %lu ms\n", end - start);
  test_printf("  平均每次重新分配周期: %lu us\n",
              (end - start) * 1000 / PERF_ITERATIONS);

  // 测试5: 压力测试 - 混合操作
  test_printf("\n[性能测试 5] 压力测试 (混合操作)\n");

  // 清空数组，防止之前测试的残留
  for (int i = 0; i < TEST_BLOCK_NUM; i++)
    test_blocks[i] = NULL;

  int stress_iters = 50;
  int stress_blocks = 50;
  start = HAL_GetTick();
  int ops_count = 0;

  for (int iter = 0; iter < stress_iters; iter++) {
    // 分配一些块
    for (int i = 0; i < stress_blocks; i++) {
      test_blocks[i] = kmalloc(rand_range(8, 64));
      if (test_blocks[i])
        ops_count++;
    }

    // 随机释放一半
    for (int i = 0; i < stress_blocks / 2; i++) {
      int idx = rand_range(0, stress_blocks - 1);
      if (test_blocks[idx]) {
        kfree(test_blocks[idx]);
        test_blocks[idx] = NULL;
        ops_count++;
      }
    }

    // 重新分配释放的槽位
    for (int i = 0; i < stress_blocks; i++) {
      if (test_blocks[i] == NULL) {
        test_blocks[i] = kmalloc(rand_range(8, 64));
        if (test_blocks[i])
          ops_count++;
      }
    }

    // 清理本轮所有
    for (int i = 0; i < stress_blocks; i++) {
      if (test_blocks[i]) {
        kfree(test_blocks[i]);
        test_blocks[i] = NULL;
        ops_count++;
      }
    }
  }
  end = HAL_GetTick();
  test_printf("  总时间: %lu ms, %d 次操作\n", end - start, ops_count);
  if (ops_count > 0)
    test_printf("  平均每次操作: %lu us\n", (end - start) * 1000 / ops_count);

  // 最终清理：确保所有内存释放
  for (int i = 0; i < TEST_BLOCK_NUM; i++) {
    if (test_blocks[i]) {
      kfree(test_blocks[i]);
      test_blocks[i] = NULL;
    }
  }

  // 验证内存完全释放
  size_t final_alloc = getAllocatedBytes();
  test_printf("  内存泄漏: %s\n", final_alloc == 0 ? "无" : "有！");

  test_printf("\n=======================================\n");
}

/* ==================== 主测试入口 ==================== */

bool kalloc_run_all_tests(void) {
  test_printf("\n========== 内存分配器测试套件 ==========\n");
  test_printf("初始状态 - 空闲:%u, 已分配:%u\n", getRemainingBytes(),
              getAllocatedBytes());

  bool all_pass = true;

  all_pass &= test_alloc_and_free();
  all_pass &= test_reverse_free();
  all_pass &= test_fragmentation();
  all_pass &= test_double_free();
  all_pass &= test_krealloc();

  test_printf("\n============ 测试总结 ==============\n");
  test_printf("最终状态 - 空闲:%u, 已分配:%u\n", getRemainingBytes(),
              getAllocatedBytes());
  test_printf("结果: %s\n", all_pass ? "全部通过" : "部分失败");
  test_printf("=========================================\n");

  return all_pass;
}