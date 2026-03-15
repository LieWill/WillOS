/**
 * @file kalloc.h
 * @brief WillOS 第一阶段内存分配方案 (v1.0) - [已废弃]
 * @date 2026-02-27
 *
 * 【历史演进说明】
 * 本文件代表了 WillOS 内存管理的首个实现版本。虽然它实现了基础的 First-Fit
 * 堆管理逻辑， 但由于无法满足现代 RTOS 的高并发与效率要求，最终被 allocator.h
 * (v2.0) 所取代。
 *
 * 与目前使用的 allocator.h (v2.0) 指标对比：
 *
 * 1. 线程安全性 (Safety)：
 *    - kalloc.c:
 * 无临界区保护。在多任务环境下内存操作非原子性，极易导致链表损坏与 HardFault。
 *    - allocator.c: 完善的临界区保护 (EnterCritical /
 * ExitCritical)，确保多任务安全。
 *
 * 2. 检索效率 (Performance)：
 *    - kalloc.c: 单向总链表。搜索空闲块复杂度为 O(N)，随块数增加效率显著下降。
 *    - allocator.c:
 * 显式双链表，空闲与已用块分离。分配速度极快且具有较好的确定性。
 *
 * 3. 内存重分配 (Realloc)：
 *    - kalloc.c: 传统的“释放 -> 查找 -> 拷贝”流程，内存抖动频繁。
 *    - allocator.c: 智能原位扩充。利用双向链表 bond
 * 指针机制，优先尝试合并相邻空闲块。
 *
 * 4. 鲁棒性 (Robustness)：
 *    - kalloc.c: 缺乏合法性校验，异常指针可能导致系统崩溃。
 *    - allocator.c: 提供 isValidMemoryBlock 校验及详尽的统计接口，便于调试。
 *
 * 总结：kalloc.h 见证了内核内存管理从“可用”到“可靠”的进化。
 */

// #ifndef __KALLOC_H__
// #define __KALLOC_H__

// #include <stddef.h>

// /**
//  * @brief 分配堆内存
//  *
//  * @param Size 要分配的内存大小（字节）
//  * @return void* 分配的内存块指针，失败返回NULL
//  */
// void *kmalloc(size_t Size);

// /**
//  * @brief 重新分配内存块大小
//  *
//  * @param block 已分配的内存块指针
//  * @param Size 新的内存大小（字节）
//  * @return void* 重新分配后的内存块指针，失败返回NULL
//  */
// void *krealloc(void *block, size_t Size); // 内存再次分配

// /**
//  * @brief 释放堆内存
//  *
//  * @param block 要释放的内存块指针
//  */
// void kfree(void* block);

// /**
//  * @brief 获取内存块大小
//  *
//  * @param block 内存块指针
//  * @return size_t 内存块大小（字节）
//  */
// size_t kBlockSize(void* block);

// #endif