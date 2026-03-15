#ifndef __KALLOC_TEST_H__
#define __KALLOC_TEST_H__

#include <stdbool.h>

/**
 * @brief 运行所有内存分配器测试
 * @return true 如果所有测试通过
 */
bool kalloc_run_all_tests(void);

/**
 * @brief 运行性能测试
 */
void kalloc_run_perf_test(void);

#endif /* __KALLOC_TEST_H__ */
