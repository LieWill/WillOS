/**
 * @file kalloc.c
 * @brief WillOS 第一阶段内存分配方案 (v1.0) - 已废弃
 * 
 * 【历史分析与演进说明】
 * 本文件代表了 WillOS 内存管理的首个实现版本。虽然它实现了最基本的 First-Fit 堆管理逻辑，
 * 但由于无法满足现代 RTOS 的高要求，最终被更先进的 allocator.c (v2.0) 所取代。
 * 
 * 与目前使用的 allocator.c (v2.0) 指标对比：
 * 
 * 1. 线程安全性 (Safety) - 演进的核心驱动力：
 *    - kalloc.c: 裸奔状态。没有任何临界区保护，在多任务并发申请内存或中断介入时，极易发生链表指针错乱，导致 HardFault。
 *    - allocator.c: 工业级保护。所有操作均被 EnterCritical / ExitCritical 严密包裹，确保在多任务环境下内存操作的原子性。
 * 
 * 2. 检索效率 (Performance)：
 *    - kalloc.c: 单向总链表结构。kmalloc 需要跳过已分配的块来寻找空闲块，搜索复杂度为 O(N)，N 为总块数。
 *    - allocator.c: 显式双链表策略（空闲与就绪分离）。kmalloc 只需在极短的空闲链表中检索，分配速度显著提升且确定性更强。
 * 
 * 3. 内存扩充逻辑 (Realloc)：
 *    - kalloc.c: 传统的“释放、寻找新块、移动、拷贝”，容易造成频繁的内存抖动。
 *    - allocator.c: 实现了智能原位扩充。通过 bond 指针机制，优先尝试合并前后相邻的空闲块来实现扩容，最大限度减少了内存拷贝。
 * 
 * 4. 鲁棒性与边界监控：
 *    - kalloc.c: 缺乏合法性校验，传入非法指针会导致不可预知的错误。
 *    - allocator.c: 提供了 isValidMemoryBlock 校验和更详细的内存统计接口，极大便利了内核调试。
 * 
 * 总结：kalloc.c 是对基本算法逻辑的初步探索，而 allocator.c 则是针对嵌入式实时环境精心打磨的完整方案。
 * 
 * ---
 */

/*
#include "kalloc.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

//堆起始地址（BSS 段结束后
extern uint32_t _end;
// 栈顶地址
extern uint32_t _estack;
// 最小堆大小
extern uint32_t _Min_Heap_Size;
// 最小栈大小
extern uint32_t _Min_Stack_Size;

// 32位内存对齐，适用于cortex-M
// 向上对齐
#define ALIGN4_UP(x)   (((uintptr_t)(x) + 3) & ~3)
// 向下对齐
#define ALIGN4_DOWN(x) ((uintptr_t)(x) & ~3)

// 堆块内存管理节点，单向链表
typedef struct KHeapListNode {
  size_t Size;                    // 这个内存块的大小
  struct KHeapListNode *next;     // 下一个
  struct KHeapListNode *previous; // 上一个
  void *block;                    // 分配的空间
} KHeapListNode_t;

// 堆空间管理器
struct KHeapManager {
  void *HeapStart;     // 堆起始地址
  void *HeapEnd;       // 堆结束地址
  size_t remaining;    // 堆剩余
  size_t MaxBlockSize; // 最大内存节点的大小
  bool inited;
  KHeapListNode_t *first;
};

static struct KHeapManager manager = {0};

static void KHeapManager_Init() {
  manager.HeapStart = &_end;
  manager.HeapEnd = (void *)((uintptr_t)&_estack - (uintptr_t)&_Min_Stack_Size);
  manager.remaining =
      manager.HeapEnd - manager.HeapStart - sizeof(KHeapListNode_t);
  manager.first = (KHeapListNode_t *)manager.HeapStart;
  manager.first->block = NULL;
  manager.first->next = NULL;
  manager.first->previous = NULL;
  manager.first->Size = manager.remaining;
}

static size_t NodeInsert(KHeapListNode_t *node, KHeapListNode_t *add) {
  add->next = node->next;
  if(node->next != NULL)
    node->next->previous = add;
  add->previous = node;
  add->block = NULL;
  size_t Size = (size_t)((uint8_t *)add - (uint8_t *)node);
  add->Size = node->Size - Size - sizeof(KHeapListNode_t);
  node->Size = (size_t)((uint8_t *)add - (uint8_t *)node - sizeof(KHeapListNode_t));
  node->next = add;
  manager.remaining -= sizeof(KHeapListNode_t);
  return node->Size;
}

//^ 为一个内存管理节点分配内存
//! 不做检查, 必须保证node节点拥有的内存大于Size + sizeof(KHeapListNode_t)
static bool TryNodeAlloc(KHeapListNode_t *node, size_t Size) {
  if(node->Size < Size)
    return false;
  node->block = node + 1;
  Size = ALIGN4_UP(Size);
  if (node->Size - sizeof(KHeapListNode_t) >= Size + 8) // 空间足够存放新的节点
  {
    KHeapListNode_t *next = (KHeapListNode_t *)(((uint8_t *)node->block) + Size);
    NodeInsert(node, next);
  }
  manager.remaining -= node->Size;
  return true;
}

// 合并两个连续的内存节点的后继节点，不合法就不合并
static bool TryNodeMerge(KHeapListNode_t *node) {
  KHeapListNode_t *next = node->next;
  if (next == NULL)
    return false;
  else if (next->block != NULL ||
           node->block != NULL) // 节点已经被使用,不进行合并
    return false;
  else {
    node->Size += next->Size + sizeof(KHeapListNode_t);
    node->next = next->next;
    if(node->next != NULL)
      node->next->previous = node;
    manager.remaining += sizeof(KHeapListNode_t);
    return true;
  }
}

static KHeapListNode_t *NodeFree(KHeapListNode_t *node) {
  KHeapListNode_t *previous = node->previous;
  KHeapListNode_t *next = node->next;
  node->block = NULL;
  manager.remaining += node->Size;
  if (previous != NULL) // 上一个内存块分配
  {
    if (TryNodeMerge(previous)) // 尝试合并上个节点和当前节点
      node = previous;
  }
  if (next != NULL) // 下一个内存块以及分配
    TryNodeMerge(node);
  return node;
}

void *kmalloc(size_t Size) {
  if (Size == 0)
    return NULL;
  if (manager.inited == false) {
    KHeapManager_Init();
    manager.inited = true;
  }
  if (Size >
      manager.remaining) // 堆空间不足，分配失败
    return NULL;
  KHeapListNode_t *pointer = manager.first;
  while (pointer != NULL) {
    if (pointer->block != NULL) // 这个块已经使用
    {
      pointer = pointer->next;
      continue;
    } 
    else  // 符合大小开始匹配
    {
      if(TryNodeAlloc(pointer, Size))
        return pointer->block;
    }
    pointer = pointer->next;
  }
  return NULL;
}

void *krealloc(void *block, size_t Size) {
  if (block == NULL)
    return kmalloc(Size);
  KHeapListNode_t *node = ((KHeapListNode_t *)block) - 1;
  KHeapListNode_t *next = node->next;
  if (Size == 0) // 如果是0就相当于free
  {
    kfree(block);
    return NULL;
  }
  if (Size == node->Size) // 大小相同不做操作
    return block;
  KHeapListNode_t *freeNode = NodeFree(node);
  if(freeNode->Size >= Size) // free后的节点刚好容纳
  {
    if(freeNode != node) // 节点位置改变，说明要移动内存
      memmove(freeNode + 1, block, node->Size);
    TryNodeAlloc(freeNode, Size);
    return freeNode->block;
  }
  else // free后节点内存不够，只能才重新寻找足够的内存块
  {
    void *data = kmalloc(Size);
    if(data == NULL) // 分配失败，恢复之前的内存块
    {
      if(freeNode->next != next)
        NodeInsert(freeNode, next);
      if(node != freeNode) // 节点往前移动了
        NodeInsert(freeNode, node);
      node->block = node + 1;
      manager.remaining -= node->Size;
      return NULL;
    }
    memcpy(data, block, node->Size);
    return data;
  }
}

void kfree(void *block) {
  if (block == NULL)
    return;
  KHeapListNode_t *node = ((KHeapListNode_t *)block) - 1;
  NodeFree(node);
}

size_t kBlockSize(void* block)
{
  KHeapListNode_t *node = ((KHeapListNode_t*)block) - 1;
  if(node->block == NULL)
    return 0;
  return node->Size;
}

*/