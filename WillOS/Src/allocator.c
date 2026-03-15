#include "allocator.h"
#include "coordinator.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/** 堆起始地址（BSS 段结束后） */
extern uint32_t _end;
/** 栈顶地址 */
extern uint32_t _estack;
/** 最小堆大小 */
extern uint32_t _Min_Heap_Size;
/** 最小栈大小 */
extern uint32_t _Min_Stack_Size;

// 32位内存对齐，适用于cortex-M
// 向上对齐32位
#define ALIGN4_UP(x) (((uintptr_t)(x) + 3) & ~3)
// 向下对齐32位
#define ALIGN4_DOWN(x) ((uintptr_t)(x) & ~3)
// 将对应地址的转换为链表
#define TOLIST(List, offset)                                                   \
  (IdleBlockList_t *)((char *)List + (size_t)offset + 8)

// 空闲块链表
typedef struct IdleBlockList {
  void *bond;
  struct IdleBlockList *next;
  struct IdleBlockList *previous;
} IdleBlockList_t;

// 分配内存链表，使用异或链表，节省内存
typedef struct AllocatedBlockList {
  void *bond;
  struct AllocatedBlockList *next;
} AllocatedBlockList_t;

// 堆空间管理器
struct KHeapManager {
  void *HeapStart;                 // 堆起始地址
  void *HeapEnd;                   // 堆结束地址
  size_t MaxBlockSize;             // 最大块的大小
  size_t MaxBlockNum;              // 最大块的数量
  IdleBlockList_t *idle;           // 空闲内存,管理空闲的内存内存块
  AllocatedBlockList_t *allocated; // 分配内存链表
  bool inited;                     // 是否初始化
};

struct KHeapManager manager = {
    .inited = false, .idle = NULL, .allocated = NULL};

static inline size_t IdleBlockSize(IdleBlockList_t *node) {
  if (node == NULL)
    return 0;
  return (size_t)node->bond - (size_t)node - sizeof(AllocatedBlockList_t);
}

static inline size_t AllocatedBlockSize(AllocatedBlockList_t *node) {
  if (node == NULL)
    return 0;
  return (size_t)node->bond - (size_t)node - sizeof(AllocatedBlockList_t);
}

static void KHeapManagerInit() {
  manager.inited = true;
  manager.HeapStart = (void *)ALIGN4_UP(&_end);
  manager.HeapEnd = (void *)((uintptr_t)&_estack - (uintptr_t)&_Min_Stack_Size);
  manager.idle = (IdleBlockList_t *)manager.HeapStart;
  manager.idle->next = NULL;
  manager.idle->previous = NULL;
  manager.idle->bond = manager.HeapEnd;
  manager.allocated = NULL;
}

// 替换一个链表节点
static void IdleListReplace(IdleBlockList_t *Src, IdleBlockList_t *Dst) {
  IdleBlockList_t *next = Src->next;
  IdleBlockList_t *previous = Src->previous;
  Dst->previous = previous;
  Dst->next = next;
  if (previous == NULL) // 链表头
    manager.idle = Dst;
  else
    previous->next = Dst;
  if (next != NULL) // 链表尾
    next->previous = Dst;
}

// 删除一个链表节点
static void IdleListDelete(IdleBlockList_t *node) {
  IdleBlockList_t *next = node->next;
  IdleBlockList_t *previous = node->previous;
  if (previous == NULL) // 链表头
    manager.idle = next;
  else
    previous->next = next;
  if (next != NULL) // next不是链表结尾
    next->previous = previous;
}

static void IdleListInsert(IdleBlockList_t *prev, IdleBlockList_t *insert) {
  if (prev == NULL) {
    insert->next = manager.idle;
    insert->previous = NULL;
    // 修复：更新原头节点的 previous 指针
    if (manager.idle != NULL)
      manager.idle->previous = insert;
    manager.idle = insert;
  } else {
    insert->previous = prev;
    insert->next = prev->next;
    if (insert->next != NULL)
      insert->next->previous = insert;
    prev->next = insert;
  }
}

static void AllocatedListInsertFront(AllocatedBlockList_t *Dst) {
  Dst->next = manager.allocated; // 即使为NULL也要赋值
  manager.allocated = Dst;
}

static void AllocatedListDelete(AllocatedBlockList_t *prev,
                                AllocatedBlockList_t *node) {
  if (prev != NULL)
    prev->next = node->next;
  else
    manager.allocated = node->next; // 修复: 应该指向下一个节点，而非NULL
}

static IdleBlockList_t *IdleLoacted(AllocatedBlockList_t *alloc) {
  IdleBlockList_t *prev = manager.idle;

  // 如果空闲链表为空，返回 NULL
  if (prev == NULL)
    return NULL;

  // 如果 alloc 在第一个空闲块之前，应该插入到头部，返回 NULL
  if ((size_t)alloc < (size_t)prev)
    return NULL;

  // 遍历寻找正确的插入位置
  while (prev->next != NULL) {
    // 如果 alloc 在 prev 和 prev->next 之间
    if ((size_t)alloc >= (size_t)prev && (size_t)alloc < (size_t)prev->next)
      return prev;
    prev = prev->next;
  }
  // alloc 在最后一个空闲块之后
  return prev;
}

static bool isValidMemoryBlock(AllocatedBlockList_t *block) {
  AllocatedBlockList_t *alloc = manager.allocated;
  for (; alloc != NULL; alloc = alloc->next) {
    if (block == alloc) {
      return true;
    }
  }
  return false;
}

static void AllocatedBlockFree(AllocatedBlockList_t *alloc) {
  uint32_t priMask = EnterCritical();
  AllocatedBlockList_t *prev = manager.allocated;

  // 安全检查：确保 allocated 链表非空
  if (prev == NULL) {
    ExitCritical(priMask);
    return;
  }

  if (prev != alloc) {
    // 遍历寻找 alloc 的前驱节点，增加空指针保护
    while (prev != NULL && prev->next != alloc)
      prev = prev->next;

    // 如果找不到 alloc，说明它不在链表中，直接返回
    if (prev == NULL) {
      ExitCritical(priMask);
      return;
    }

    AllocatedListDelete(prev, alloc);
  } else {
    AllocatedListDelete(NULL, alloc);
  }

  IdleBlockList_t *node = (IdleBlockList_t *)alloc;
  IdleBlockList_t *previous = IdleLoacted(alloc);
  IdleListInsert(previous, node);
  previous = node->previous;
  IdleBlockList_t *next = node->next;

  if (previous != NULL && previous->bond == node) // 两个空闲块相互靠近，合并
  {
    previous->bond = node->bond;
    IdleListDelete(node);
    node = previous;
  }
  if (next != NULL && node->bond == next) // 两个空闲块相互靠近，合并
  {
    node->bond = next->bond;
    IdleListDelete(next);
  }
  ExitCritical(priMask);
}

void *kmalloc(size_t Size) {
  uint32_t priMask = EnterCritical();
  if (manager.inited == false)
    KHeapManagerInit();
  if (Size == 0) {
    ExitCritical(priMask);
    return NULL;
  } else
    Size = ALIGN4_UP(Size + sizeof(AllocatedBlockList_t)); // 修复：加上头部大小

  IdleBlockList_t *node = manager.idle;
  for (; node != NULL; node = node->next) {
    IdleBlockList_t *alloc = TOLIST(node, Size);
    if ((size_t)(alloc) <=
        (size_t)(node->bond)) // 修复: 使用 <= 而不是 <，允许刚好等于的情况
    {
      if ((size_t)(alloc) + sizeof(AllocatedBlockList_t) <
          (size_t)(node->bond)) // 足够容纳内存分配节点和新的空闲块
      {
        alloc->bond = node->bond;
        IdleListReplace(node, alloc);
        node->bond = alloc;
        AllocatedListInsertFront((AllocatedBlockList_t *)node);
      } else {
        // 空闲块大小刚好或略大于请求大小，直接使用整个块
        IdleListDelete(node);
        AllocatedListInsertFront((AllocatedBlockList_t *)node);
      }
      ExitCritical(priMask);
      return ((void *)node) + sizeof(AllocatedBlockList_t);
    }
  }
  ExitCritical(priMask);
  return NULL;
}

void *krealloc(void *block, size_t Size) // 内存再次分配
{
  uint32_t priMask = EnterCritical();
  AllocatedBlockList_t *Block = block - sizeof(AllocatedBlockList_t);
  if (Size == 0) {
    ExitCritical(priMask);
    kfree(block);
    return NULL;
  }
  if (isValidMemoryBlock(Block)) {
    size_t TotalSize = ALIGN4_UP(Size + sizeof(AllocatedBlockList_t));
    size_t blockSize = AllocatedBlockSize(Block);
    if (blockSize >= TotalSize) // 太小的进行切块
    {
      if (blockSize > TotalSize + sizeof(IdleBlockList_t)) {
        IdleBlockList_t *freeBlock = TOLIST(Block, TotalSize);
        freeBlock->bond = Block->bond;
        Block->bond = freeBlock;
        IdleBlockList_t *previous = IdleLoacted(Block);
        IdleListInsert(previous, freeBlock);
      }
      ExitCritical(priMask);
      return block;
    } else // 块大要进行扩充
    {
      IdleBlockList_t *prev = IdleLoacted(Block);
      // 安全检查：如果 prev 为 NULL，走 fallback 路径
      if (prev == NULL) {
        // fallback to malloc
      } else {
        IdleBlockList_t *next = prev->next;
        size_t PrevSize = IdleBlockSize(prev);
        size_t NextSize = IdleBlockSize(next);

        if (NextSize + blockSize >= TotalSize &&
            Block->bond == next) // 两个空闲块相邻(而且大小足够)
        {
          Block->bond = next->bond;
          IdleListDelete(next);
          ExitCritical(priMask);
          return block;
        } else if (PrevSize + blockSize + NextSize >= TotalSize &&
                   prev->bond == Block) {
          IdleListDelete(prev);
          prev->bond = Block->bond;
          prev->next = (void *)Block->next;
          AllocatedBlockList_t *AllocIter = manager.allocated;
          if (AllocIter == Block)
            manager.allocated = (void *)prev;
          else {
            while (AllocIter != NULL && AllocIter->next != Block)
              AllocIter = AllocIter->next;
            if (AllocIter)
              AllocIter->next = (void *)prev;
            // 错误处理略
          }
          if (next && Block->bond == next) {
            IdleListDelete(next);
            prev->bond = next->bond;
          }
          // 内存搬运
          memmove((AllocatedBlockList_t *)prev + 1, Block + 1,
                  blockSize - sizeof(AllocatedBlockList_t));
          ExitCritical(priMask);
          return (AllocatedBlockList_t *)prev + 1;
        }
      }

      // Fallback
      void *new;
      ExitCritical(priMask); // 解锁后调用 kmalloc
      new = kmalloc(Size);
      if (new != NULL) {
        size_t oldUserSize = blockSize - sizeof(AllocatedBlockList_t);
        size_t copySize = (oldUserSize < Size) ? oldUserSize : Size;
        memcpy(new, block, copySize);
        AllocatedBlockFree(Block);
      }
      return new;
    }
  } else {
    ExitCritical(priMask);
    return NULL;
  }
}

bool kfree(void *block) {
  uint32_t priMask = EnterCritical();
  AllocatedBlockList_t *freeBlock = block - sizeof(AllocatedBlockList_t);
  if (isValidMemoryBlock(freeBlock)) {
    ExitCritical(priMask);
    AllocatedBlockFree(freeBlock);
    return true;
  }
  ExitCritical(priMask);
  return false;
}

// 获取剩余的堆内存
size_t getRemainingBytes() {
  uint32_t priMask = EnterCritical();
  if (manager.inited == false)
    KHeapManagerInit();
  IdleBlockList_t *idle = manager.idle;
  size_t res = 0;
  for (; idle != NULL; idle = idle->next) {
    res += IdleBlockSize(idle);
  }
  ExitCritical(priMask);
  return res;
}

// 获取使用的堆内存
size_t getAllocatedBytes() {
  uint32_t priMask = EnterCritical();
  if (manager.inited == false)
    KHeapManagerInit();
  AllocatedBlockList_t *alloc = manager.allocated;
  size_t res = 0;
  for (; alloc != NULL; alloc = alloc->next) {
    res += (size_t)AllocatedBlockSize(alloc) + sizeof(AllocatedBlockList_t);
  }
  ExitCritical(priMask);
  return res;
}

// 判断这个位置的内存是否合法
MemoryBoundary_t kIsBlockFeasible(void *block) {
  MemoryBoundary_t mem;
  uint32_t priMask = EnterCritical();
  AllocatedBlockList_t *alloc = manager.allocated;
  if (block > manager.HeapEnd || block < manager.HeapStart) {
    ExitCritical(priMask);
    return (MemoryBoundary_t){0};
  }
  for (; alloc != NULL; alloc = alloc->next) {
    mem.start = (void *)alloc + sizeof(AllocatedBlockList_t);
    mem.end = alloc->bond - 1;
    if (block >= mem.start && block <= mem.end) {
      ExitCritical(priMask);
      return mem;
    }
  }
  ExitCritical(priMask);
  return (MemoryBoundary_t){0};
}

// 调试：获取空闲链表中的块数量
size_t getIdleBlockCount(void) {
  uint32_t priMask = EnterCritical();
  size_t count = 0;
  IdleBlockList_t *idle = manager.idle;
  for (; idle != NULL; idle = idle->next) {
    count++;
  }
  ExitCritical(priMask);
  return count;
}