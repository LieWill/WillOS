/**
 * @file allocator.h
 * @brief WillOS 内存分配器头文件
 * 
 * 本文件定义了 WillOS 操作系统的内存分配器接口，提供内存的分配、重新分配和释放等功能。
 * 
 * @par 主要功能
 * | 功能 | 描述 |
 * |------|------|
 * | 内存分配 | 从堆中分配指定大小的内存 |
 * | 内存重分配 | 调整已分配内存块的大小 |
 * | 内存释放 | 释放不再使用的内存块 |
 * | 内存信息查询 | 获取内存块大小、剩余内存和已分配内存等信息 |
 * | 内存合法性检查 | 检查内存地址是否合法 |
 * | 调试功能 | 获取空闲链表中的块数量 |
 * 
 * @par 主要数据结构
 * | 结构名 | 描述 |
 * |--------|------|
 * | MemoryBoundary_t | 内存边界结构，用于表示内存块的起始和结束地址 |
 * 
 * @par 主要函数
 * | 函数名 | 返回值 | 描述 |
 * |--------|--------|------|
 * | kmalloc | void* | 分配指定大小的堆内存 |
 * | krealloc | void* | 重新分配内存块大小 |
 * | kfree | bool | 释放堆内存，成功返回true |
 * | kBlockSize | size_t | 获取内存块大小 |
 * | getRemainingBytes | size_t | 获取剩余的堆内存大小 |
 * | getAllocatedBytes | size_t | 获取已使用的堆内存大小 |
 * | kIsBlockFeasible | MemoryBoundary_t | 检查并获取内存块边界 |
 * | getIdleBlockCount | size_t | 获取空闲链表中的块数量 |
 */
#ifndef __ALLOCATOR_H__
#define __ALLOCATOR_H__

#include <stdbool.h>
#include <stddef.h>

/**
 * @brief 内存边界结构
 * 
 * 用于表示内存块的起始和结束地址。
 */
typedef struct {
  void *start; // 内存块起始地址
  void *end;   // 内存块结束地址
} MemoryBoundary_t;

/**
 * @brief 分配堆内存
 * 
 * @param Size 要分配的内存大小（字节）
 * @return void* 分配的内存块指针，失败返回NULL
 */
void *kmalloc(size_t Size);

/**
 * @brief 重新分配内存块大小
 * 
 * @param block 已分配的内存块指针
 * @param Size 新的内存大小（字节）
 * @return void* 重新分配后的内存块指针，失败返回NULL
 */
void *krealloc(void *block, size_t Size);

/**
 * @brief 释放堆内存
 * 
 * @param block 要释放的内存块指针
 * @return bool 释放成功返回true，失败返回false
 */
bool kfree(void *block);

/**
 * @brief 获取内存块大小
 * 
 * @param block 内存块指针
 * @return size_t 内存块大小（字节）
 */
size_t kBlockSize(void *block);

/**
 * @brief 获取剩余的堆内存
 * 
 * @return size_t 剩余堆内存大小（字节）
 */
size_t getRemainingBytes();

/**
 * @brief 获取已使用的堆内存
 * 
 * @return size_t 已使用堆内存大小（字节）
 */
size_t getAllocatedBytes();

/**
 * @brief 判断内存地址是否合法
 * 
 * @param block 内存块指针
 * @return MemoryBoundary_t 不合法返回两个成员都为NULL的结构，成功返回合法内存地址的起始到结束
 */
MemoryBoundary_t kIsBlockFeasible(void *block);

/**
 * @brief 获取空闲链表中的块数量（调试用）
 * 
 * @return size_t 空闲链表中的块数量
 */
size_t getIdleBlockCount(void);

#endif