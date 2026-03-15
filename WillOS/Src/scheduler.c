#include "scheduler.h"

#include <stddef.h>
#include <string.h>

#include "WillOS.h"
#include "Will_Type.h"
#include "allocator.h"
#include "coordinator.h"

/** 初始 xPSR 值: Thumb 状态 */
#define INITIAL_XPSR 0x01000000UL

extern void *_first_task_sp;
extern uint32_t _estack;
extern uint32_t _stack_start;
extern void os_yield(void);
void SchedulerSwitch(void);

// 时间戳用于阻塞态任务调度
static uint32_t ticktime = 0;
static bool is_os_running = false;

#if (CPU_USAGE_DETECTION == 1)
static uint32_t cpu_unusage = 0;
static uint32_t cpu_usage = 0;
// 获取cpu使用率 (0.0 - 1.0)
float Thread_Usage() {
  uint32_t usage = cpu_usage;
  uint32_t unusage = cpu_unusage;
  if (usage == 0)
    return 0.0f;
  return 1.0f - ((float)unusage / (float)usage);
}
#endif

// 系统中断需要的栈空间
uint8_t isr_stack[ISR_STACK_SIZE] __attribute__((aligned(8)));
// 空闲任务栈(不做任何事情)
static uint8_t idle_stack[256] __attribute__((aligned(8)));

// 静态初始化空闲任务，不使用动态内存分配
static TCB_Ring_t IdleTCB;

static void *idle_task(void *arg) {
  for (;;) {
  }
  return NULL;
}

static TCB_Ring_t MainTask = {
    .StackPointer = NULL,
    .priority = MAIN_TASK_PARORITY,
};

// 运行态任务
TCB_Ring_t *current_tcb = NULL;
// 就绪态任务(任务优先级是一样的)
static TCB_Ring_t *Ready = NULL;
// 低优先级任务(有序表，优先级从大到小)
static TCB_Ring_t *Lowpriority = NULL;
// 阻塞态任务(有序表，按唤醒时间从小到大)
static TCB_Ring_t *Blocked = NULL;
// 挂起态任务
static TCB_Ring_t *Suspended = NULL;

static TCB_Ring_t *TaskToFree = NULL;

// 环合并
static void RingMerge(TCB_Ring_t *ring1, TCB_Ring_t *ring2) {
  TCB_Ring_t *ring1tail;
  TCB_Ring_t *ring2tail;
  if (ring1->next == ring1) // 目标是单节点环
    ring1tail = ring1;
  else
    ring1tail = ring1->prev;
  if (ring2->next == ring2) // 源是单节点环
    ring2tail = ring2;
  else
    ring2tail = ring2->prev;
  // 头尾相连
  ring2tail->next = ring1;
  ring1->prev = ring2tail;
  ring1tail->next = ring2;
  ring2->prev = ring1tail;
}

// 动态创建环节点
static TCB_Ring_t *newRingNode(uint32_t Size, uint32_t Priority,
                               void **return_val) {
  TCB_Ring_t *new = (TCB_Ring_t *)kmalloc(Size + sizeof(TCB_Ring_t));
  if (new == NULL)
    return NULL;
  new->StackBasePinter = (void *)((uint8_t *)new + sizeof(TCB_Ring_t));
  new->StackPointer = (void *)((uint8_t *)new->StackBasePinter + Size);
  new->StackSize = Size;
  new->priority = Priority;
  new->next = new;
  new->prev = new;
  new->ID = (uint32_t)new ^ 0x20000000;
  new->SleepUntil = 0;
  new->suspended = NULL;
  new->mutex = NULL;
  new->return_val = return_val;
  return new;
}

static void detachNodeFromRing(TCB_Ring_t *node) {
  node->prev->next = node->next;
  node->next->prev = node->prev;
  node->next = node;
  node->prev = node;
}

static void detachRingFromRing(TCB_Ring_t *head, TCB_Ring_t *tail) {
  head->prev->next = tail->next;
  tail->next->prev = head->prev;

  head->prev = tail;
  tail->next = head;
}

static bool isNodeInRing(TCB_Ring_t *ring, TCB_Ring_t *node) {
  if (ring == NULL)
    return false;
  TCB_Ring_t *first = ring;
  do {
    if (ring == node)
      return true;
    ring = ring->next;
  } while (ring != first);
  return false;
}

// 使用的时候需要校验
static inline TCB_Ring_t *threadToTCB(Thread_t *thread) {
  return (TCB_Ring_t *)(thread->ID ^ 0x20000000);
}

// 顺序表从小到大
static void toLowpriority(TCB_Ring_t *ring) {
  if (Lowpriority == NULL)
    Lowpriority = ring;
  else {
    TCB_Ring_t *prev = Lowpriority;
    if (ring->priority <= prev->priority) {
      RingMerge(prev, ring);
      Lowpriority = ring;
    } else {
      while (prev->next != Lowpriority &&
             prev->next->priority <= ring->priority)
        prev = prev->next;
      RingMerge(prev->next, ring);
    }
  }
}

// 阻塞态任务(有序表，按唤醒时间从小到大)
// 使用有符号差值比较，安全处理 ticktime 回绕
static void toBlocked(TCB_Ring_t *node) {
  if (Blocked == NULL)
    Blocked = node;
  else {
    TCB_Ring_t *prev = Blocked;
    // node 唤醒时间 <= 头结点唤醒时间 → 插入到最前面
    if ((int32_t)(node->SleepUntil - prev->SleepUntil) <= 0) {
      RingMerge(prev, node);
      Blocked = node;
    } else {
      // 在环中找到合适位置：跳过唤醒时间比 node 更早的节点
      while (prev->next != Blocked &&
             (int32_t)(prev->next->SleepUntil - node->SleepUntil) < 0)
        prev = prev->next;
      RingMerge(prev->next, node);
    }
  }
}

static inline uint32_t get_r0_current_value(void) {
  uint32_t r0_val;
  // 使用内联汇编，把硬件 r0 寄存器的值 MOV 到 C 语言变量 r0_val 中
  // "=r" 表示这是一个输出操作数，绑定到一个通用寄存器
  __asm volatile("MOV %0, r0\n" : "=r"(r0_val));
  return r0_val;
}

// 任务结束的时候的返回处理函数
// 当任务结束的时候就挂起任务
static void TaskReturn() {
  // 利用函数返回会把值赋值在r0的特点，捕获线程的返回值
  uint32_t res = get_r0_current_value();
  uint32_t priMask = EnterCritical();
  *(current_tcb->return_val) = (void *)res;
  ExitCritical(priMask);
  Scheduler_Delete(current_tcb);
}

// 初始化任务栈
static void InitTaskStack(TCB_Ring_t *tcb, TreadFunction_t task, void *ptr) {

  uint32_t *pStack = tcb->StackPointer;
  /* 8 字节对齐 */
  pStack = (uint32_t *)((uint32_t)pStack & ~0x07UL);

  /* 模拟硬件压栈 (异常进入时 CPU 自动保存的寄存器) */
  *(--pStack) = INITIAL_XPSR;         /* xPSR: Thumb 模式 */
  *(--pStack) = (uint32_t)task;       /* PC: 任务入口地址 */
  *(--pStack) = (uint32_t)TaskReturn; /* LR: 任务返回地址 (EXC_RETURN) */
  *(--pStack) = 0x12121212UL;         /* R12 */
  *(--pStack) = 0x03030303UL;         /* R3 */
  *(--pStack) = 0x02020202UL;         /* R2 */
  *(--pStack) = 0x01010101UL;         /* R1 */
  *(--pStack) = (uint32_t)ptr;        /* R0: 任务参数 */

  /* 软件手动保存的寄存器 (R4-R11, EXC_RETURN) */
  *(--pStack) = 0xFFFFFFFD; /* EXC_RETURN (Thread mode, PSP, Standard Frame) */
  *(--pStack) = 0x11111111UL; /* R11 */
  *(--pStack) = 0x10101010UL; /* R10 */
  *(--pStack) = 0x09090909UL; /* R9 */
  *(--pStack) = 0x08080808UL; /* R8 */
  *(--pStack) = 0x07070707UL; /* R7 */
  *(--pStack) = 0x06060606UL; /* R6 */
  *(--pStack) = 0x05050505UL; /* R5 */
  *(--pStack) = 0x04040404UL; /* R4 */

  tcb->StackPointer = pStack;
}

static TCB_Ring_t **isTCB_Exit(TCB_Ring_t *node) {
  if (isNodeInRing(Ready, node))
    return &Ready;
  if (isNodeInRing(Lowpriority, node))
    return &Lowpriority;
  if (isNodeInRing(Blocked, node))
    return &Blocked;
  if (isNodeInRing(Suspended, node))
    return &Suspended;
  return NULL;
}

// 创建任务为任务分配任务栈空间，加入到挂起态
bool ThreadCreate(Thread_t *thread, TreadFunction_t task, void *ptr,
                  uint32_t StackSize, uint32_t Priority) {
  uint32_t priMask = EnterCritical();
  if (thread->ID != 0)
    return false;
  TCB_Ring_t *node = newRingNode(StackSize, Priority, &thread->return_val);
  if (node == NULL) {
    ExitCritical(priMask);
    return false;
  }
  InitTaskStack(node, task, ptr);
  if (Suspended == NULL)
    Suspended = node;
  else
    RingMerge(Suspended, node);
  thread->ID = node->ID;
  ExitCritical(priMask);
  return true;
}

uint32_t ThreadGetId() {
  if (current_tcb == NULL)
    return 0;
  return current_tcb->ID;
}

bool Scheduler_Delete(TCB_Ring_t *tcb) {
  if (tcb == &MainTask || tcb == &IdleTCB)
    return false;
  uint32_t priMask = EnterCritical();
  TCB_Ring_t **target = isTCB_Exit(tcb);
  if (target == NULL) {
    ExitCritical(priMask);
    return false;
  }
  if ((*target)->next == *target) //
    *target = NULL;
  else {
    if (*target == tcb)
      *target = tcb->next;
    detachNodeFromRing(tcb);
  }

  if (tcb->mutex != NULL) {
    mutex_t *m = tcb->mutex;
    TCB_Ring_t *wait = m->getter;
    if (wait == tcb)
      m->getter = wait->suspended;
    else if (wait != NULL) {
      TCB_Ring_t *next = wait->suspended;
      while (next != NULL) {
        if (next == tcb) {
          wait->suspended = next->suspended;
          tcb->suspended = NULL;
          tcb->mutex = NULL;
          break;
        }
        wait = next;
        next = next->suspended;
      }
    }
  }
  TCB_Ring_t *suspend = tcb->suspended;
  while (suspend != NULL) {
    TCB_Ring_t *next = suspend->suspended;
    suspend->suspended = NULL;
    Scheduler_Detach(suspend);
    suspend = next;
  }
  if (tcb == current_tcb) {
    TaskToFree = tcb;
  } else {
    kfree(tcb);
  }
  ExitCritical(priMask);
  if (tcb == current_tcb)
    os_yield();
  return true;
}

// 删除任务：从就绪态/阻塞态/挂起态中删除任务，并回收资源
// 注意：如果删除正在运行的任务，无法立即回收资源，需要等到下次调度切换时才能回收
bool ThreadDelete(Thread_t *thread) {
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *node;
  if (thread == NULL) {
    node = current_tcb;
  } else {
    node = threadToTCB(thread);
    thread->ID = 0;
    thread->return_val = NULL;
  }
  ExitCritical(priMask);
  return Scheduler_Delete(node);
}

void ThreadYield() { os_yield(); }

bool ThreadClone(Thread_t *res, Thread_t *target) {
  volatile uint32_t priMask = EnterCritical();
  TCB_Ring_t *tcb;
  bool is_current = false;

  // 1. 获取目标任务块（TCB）。
  // 如果 target 为 NULL，说明需要从当前任务自身进行拷贝，其行为类似于 Unix 的
  // fork()， 复制当前线程的完整执行状态。
  if (target == NULL) {
    tcb = current_tcb;
    is_current = true;
  } else
    tcb = threadToTCB(target);

  TCB_Ring_t **ring = isTCB_Exit(tcb);
  if (res->ID != 0 || (target != NULL && target->ID == 0) || ring == NULL) {
    ExitCritical(priMask);
    return false;
  }

  // 2. 为新任务分配一块同等大小的栈内存，以及一个新的 TCB。
  uint32_t stackSize = tcb->StackSize;

  TCB_Ring_t *new = newRingNode(stackSize, tcb->priority, &res->return_val);
  if (new == NULL) {
    ExitCritical(priMask);
    return false;
  }

  // 修正: 检查 res
  // 是否位于将被拷贝的父线程栈中。如果是，我们要计算其相对于子栈底的偏移量
  // 这样子线程返回时，就会写入它“自己”的栈，而不是去写父线程的（这可能导致父线程栈内存被踩坏甚至是悬垂指针崩溃）。
  uint32_t res_addr = (uint32_t)res;
  uint32_t tcb_start = (uint32_t)tcb->StackBasePinter;
  uint32_t tcb_end = tcb_start + stackSize;

  if (res_addr >= tcb_start && res_addr < tcb_end) {
    uint32_t offset = res_addr - tcb_start;
    // 由于 Thread_t 的结构是 { uint32_t ID, void* return_val }，所以 offsetof
    // 可以简单地加 4（注意指针强转） 或者利用 offsetof 需要 #include <stddef.h>
    new->return_val =
        (void **)((uint32_t)new->StackBasePinter + offset + sizeof(uint32_t));
  }

  // 3. 继承其它任务相关的配置（锁、被挂起队列、休眠时间等）
  new->mutex = tcb->mutex;
  if (new->mutex != NULL) {
    new->suspended = tcb->suspended;
    tcb->suspended = new;
  } else
    new->suspended = NULL;
  new->SleepUntil = tcb->SleepUntil;

  res->ID = new->ID;
  // 4. 将克隆好的任务加入挂起队列，等待 Join 或 Detach 后才能运行
  if (Suspended == NULL)
    Suspended = new;
  else
    RingMerge(Suspended, new);

  if (is_current) {
    // ==== 核心机制：当前正在运行线程的自我复制（类似于 fork） ====

    // a. 获取当前的实际硬件栈顶指针 PSP (Process Stack Pointer)
    uint32_t current_psp;
    __asm volatile("mrs %0, psp" : "=r"(current_psp));

    // b. 根据旧栈已被使用的容量，换算并定位出新栈中对应的 PSP 地址
    uint32_t usedStackSize =
        (uint32_t)tcb->StackBasePinter + stackSize - current_psp;
    uint32_t new_psp =
        (uint32_t)new->StackBasePinter + stackSize - usedStackSize;

    // c. 复制整个栈的内存内容。
    // 这至关重要：子线程会继承父线程调用栈上的所有局部变量、返回地址，包括当前的
    // priMask 状态！
    memcpy(new->StackBasePinter, tcb->StackBasePinter, stackSize);

    // d. 获取所有非易失性通用寄存器（R4-R11）（被调用者保存）
    uint32_t r4, r5, r6, r7, r8, r9, r10, r11;
    __asm volatile("mov %0, r4\n"
                   "mov %1, r5\n"
                   "mov %2, r6\n"
                   "mov %3, r7\n"
                   "mov %4, r8\n"
                   "mov %5, r9\n"
                   "mov %6, r10\n"
                   "mov %7, r11\n"
                   : "=r"(r4), "=r"(r5), "=r"(r6), "=r"(r7), "=r"(r8), "=r"(r9),
                     "=r"(r10), "=r"(r11));

    // e. 为子线程在栈上**伪造一个异常入栈帧 (Exception Frame)**
    // Cortex-M 系列在异常返回时严格要求异常栈帧（即压栈前的 SP+32 或
    // SP+104）必须按8字节对齐。 如果当前 new_psp
    // 未对齐，必须模拟硬件在被中断时的自动对齐行为：将 SP 减去 4 字节，
    // 并将进入异常前的 xPSR 寄存器第 9 位置 1 以表示该位移。
    uint32_t hw_frame_top = new_psp;
    uint32_t xpsr_val = 0x01000000UL; // Thumb 位必须为1

    if (hw_frame_top & 0x04) {
      hw_frame_top -= 4;    // 强制8字节对齐
      xpsr_val |= (1 << 9); // 设置第9位，指示硬件在出栈时需自动补充4字节
    }

    uint32_t *new_sp = (uint32_t *)hw_frame_top;

    *(--new_sp) = xpsr_val; /* 1. xPSR */

    // 2. PC (程序计数器): 异常返回后执行的首句代码地址。
    // 细节：ARM Cortex-M 只支持 Thumb 指令集，故执行地址的 LSB (最低位) 必须为
    // 1！
    *(--new_sp) = (uint32_t)&&child_resume | 1;

    *(--new_sp) = 0xFFFFFFFD;   /* 3. LR (Return to Thread mode using PSP) */
    *(--new_sp) = 0x12121212UL; /* 4. R12 */
    *(--new_sp) = 0x03030303UL; /* 5. R3 */
    *(--new_sp) = 0x02020202UL; /* 6. R2 */
    *(--new_sp) = 0x01010101UL; /* 7. R1 */
    *(--new_sp) = 0;            /* 8. R0: 子线程得到0返回值 */

    // f. 将任务切换 (Context Switch) 时需要的软件上下文(R4-R11,
    // EXC_RETURN)布置到栈中
    *(--new_sp) = 0xFFFFFFFD; /* EXC_RETURN */
    *(--new_sp) = r11;
    *(--new_sp) = r10;
    *(--new_sp) = r9;
    *(--new_sp) = r8;
    *(--new_sp) = r7;
    *(--new_sp) = r6;
    *(--new_sp) = r5;
    *(--new_sp) = r4;

    // g. 在子任务控制块中留下最新的栈顶指针
    new->StackPointer = new_sp;

    // 贯穿到底：
    // 父线程执行完上述所有克隆动作后，会顺着代码流运行到 child_resume；
    // 而子线程在未来某刻被调度时，由于我们在栈里把 PC 塞成了 child_resume
    // 的地址， 它“醒来”后的第一句话，也完全是从 child_resume 开始执行！
    // 重点：由于栈的完全拷贝，子线程也拥有了完整的 priMask
    // 本地变量内存副本，所以退出临界区依然有效合法。

  child_resume:
    ExitCritical(priMask);
    // 子线程识别逻辑：如果当前 TCB 等于刚才创建的 new，说明我们是子线程
    return true;
  } else {
    // ==== 其它静态或非当前(挂起/就绪)线程的复制机制 ====
    // 对于不在运行的线程，它们的上下文早就在栈里保存好了。我们只需要拷贝堆栈并设定好相应的偏移指针。
    uint32_t usedStackSize = (uint32_t)tcb->StackBasePinter + stackSize -
                             (uint32_t)tcb->StackPointer;
    new->StackPointer =
        (void *)((uint32_t)new->StackBasePinter + stackSize - usedStackSize);

    memcpy(new->StackBasePinter, tcb->StackBasePinter, stackSize);

    ExitCritical(priMask);
    return true;
  }
}

void *ThreadGetReturn(Thread_t *thread) {
  uint32_t priMask = EnterCritical();
  if (thread->ID == 0) {
    ExitCritical(priMask);
    return NULL;
  }

  TCB_Ring_t *tcb = threadToTCB(thread);
  if (isTCB_Exit(tcb) == NULL) {
    // 线程已经运行结束并且 TCB 已被释放
    void *ret = thread->return_val;
    thread->ID = 0; // 标记为已完全回收
    ExitCritical(priMask);
    return ret;
  }

  // 线程还在运行，需要挂起当前线程等待目标线程运行完毕
  // 注意：千万不要双向赋值形成环形链表！这会导致死循环和 HardFault！
  current_tcb->suspended = NULL;
  tcb->suspended = current_tcb;
  ExitCritical(priMask);
  Scheduler_Suspend(current_tcb);

  // 被唤醒后，记录返回值并清空 ID
  void *ret = thread->return_val;
  thread->ID = 0;
  return ret;
}

// 将挂起状态的任务加入就绪态
static void Scheduler_SuspendToReady(TCB_Ring_t *node) {
  uint32_t priMask = EnterCritical();
  if (Suspended->next == Suspended) // 单节点直接清空
    Suspended = NULL;
  else {
    if (node == Suspended) // 如果摘出的是头指针，先移到下一个
      Suspended = Suspended->next;
    detachNodeFromRing(node);
  }
  if (Ready == NULL)
    Ready = node;
  else if (Ready->priority == node->priority)
    RingMerge(Ready, node);
  else if (Ready->priority < node->priority) // 新任务优先级低于就绪队列
    toLowpriority(node);
  else // 新任务优先级高于就绪队列
  {
    if (Lowpriority == NULL)
      Lowpriority = Ready;
    else
      toLowpriority(Ready);
    Ready = node;
  }
  ExitCritical(priMask);
}

void SchedulerStart() {
  /*
   * 首次初始化：复用裸机剩余栈空间作为主线程任务栈
   * ─────────────────────────────────────────────────
   * 裸机启动时 MSP 从 _estack (RAM 顶部) 向下增长：
   *
   *   _estack (0x20020000)  ┐
   *       │  main() 已用栈帧  │ ← Reset_Handler → main() 一路消耗
   *       │        ...        │
   *   MSP (当前位置)          │
   *       │                   │
   *       │  未使用的栈空间    │ ← 这部分可以回收给主线程使用
   *       │                   │
   *   _stack_start            ┘   栈底（链接脚本中定义）
   *
   * OS 启动后所有用户任务都切换到 PSP 运行，MSP 仅用于
   * 中断处理（中断栈帧很浅，通常几十字节即可），因此裸机
   * 预留的大片 MSP 栈空间可以安全地复用为主线程的任务栈，
   * 无需额外 kmalloc 分配。
   *
   * MainTask 是静态 TCB，代表调用 main() 的线程。它不像
   * 其他线程那样通过 newRingNode 动态分配，而是直接将
   * StackBasePinter 指向裸机栈底 _stack_start，从而"继承"
   * 裸机的剩余栈空间。
   */
  uint32_t priMask = EnterCritical();
  /* 初始化 MainTask TCB —— 代表 main() 函数所在的线程 */
  MainTask.ID = (uint32_t)&MainTask ^ 0x20000000;
  MainTask.next = &MainTask;
  MainTask.prev = &MainTask;
  MainTask.suspended = NULL;
  MainTask.SleepUntil = 0;
  /* 复用裸机 MSP 栈空间 [_stack_start, _estack) 作为主线程任务栈 */
  MainTask.StackBasePinter = (void *)&_stack_start;
  MainTask.StackPointer = (void *)&_estack;
  MainTask.StackSize = (uint32_t)&_estack - (uint32_t)&_stack_start;
  MainTask.mutex = NULL;

  /* 将 MainTask 加入就绪环（按优先级） */
  if (Ready->priority == MainTask.priority) {
    RingMerge(Ready, &MainTask);
  } else if (Ready->priority > MainTask.priority) {
    if (Lowpriority == NULL)
      Lowpriority = Ready;
    else
      toLowpriority(Ready);
    Ready = &MainTask;
  } else {
    toLowpriority(&MainTask);
  }
  /* current_tcb 指向第一个就绪任务，SchedulerStart 将从这里启动 */
  current_tcb = Ready;
  ExitCritical(priMask);
  // 设置 PendSV 为最低优先级，避免抢占 SysTick
  *((volatile uint32_t *)0xE000ED20) |= (0xFFU << 16);

  current_tcb = &MainTask;

  /*
   * 纯汇编切栈：将 main() 的执行切换到 PSP，并且为 MSP 分配全新的中断栈。
   * 不能重置 MSP 为 _estack，因为 main() 还在使用那段内存，重置会导致
   * 后续的中断压栈直接覆盖 main 的局部变量和返回地址！
   */
  extern void switch_msp_to_psp(uint32_t isr_msp_top);
  switch_msp_to_psp((uint32_t)(isr_stack + sizeof(isr_stack)));

  /*
   * 必须在 switch_msp_to_psp 之后才置 true！
   * 否则 SysTick 在 PSP 未初始化时触发 PendSV → HardFault
   */
  is_os_running = true;
}

void ThreadSleep(uint32_t ms) {
  if (ms == 0)
    return;
  if (current_tcb == NULL) {
    SchedulerStart();
    os_yield();
  }
  uint32_t priMask = EnterCritical();
  current_tcb->SleepUntil = ticktime + ms;

  if (isNodeInRing(Ready, current_tcb)) {
    if (Ready->next == Ready)
      Ready = NULL;
    else {
      if (Ready == current_tcb)
        Ready = current_tcb->next;
      detachNodeFromRing(current_tcb);
    }
  } else if (isNodeInRing(Lowpriority, current_tcb)) {
    if (Lowpriority->next == Lowpriority)
      Lowpriority = NULL;
    else {
      if (Lowpriority == current_tcb)
        Lowpriority = current_tcb->next;
      detachNodeFromRing(current_tcb);
    }
  }

  toBlocked(current_tcb);
  ExitCritical(priMask);
  os_yield();
}

void ThreadSwitchContext() { SchedulerSwitch(); }

void OsSwitch() {
  if (is_os_running) {
    ticktime++;
    os_yield();
  }
}

void SchedulerSwitch() {
  uint32_t priMask = EnterCritical();
  // 释放上一次调度中标记为待释放的任务（任务自删除时无法立即 kfree）
#if (CPU_USAGE_DETECTION == 1)
  cpu_usage++;
#endif
  if (TaskToFree != NULL) {
    kfree(TaskToFree);
    TaskToFree = NULL;
  }
  if (Blocked != NULL) { // 阻塞环不为空
    while (Blocked != NULL && (int32_t)(ticktime - Blocked->SleepUntil) >= 0) {
      TCB_Ring_t *single = Blocked;
      if (single->next == single) {
        Blocked = NULL;
      } else {
        Blocked = single->next;
        detachNodeFromRing(single);
      }

      if (Ready == NULL) { // 就绪态为空，加入到就绪态
        Ready = single;
      } else if (Ready->priority >
                 single->priority) { // single优先级更高 (值越小优先级越高)
        toLowpriority(Ready);
        Ready = single;
      } else if (Ready->priority ==
                 single->priority) { // 就绪态优先级等于当前任务
        RingMerge(Ready, single);
      } else { // single优先级更低
        toLowpriority(single);
      }
    }
  }
  if (Ready != NULL) {
    current_tcb = Ready;
    Ready = Ready->next;
  } else if (Lowpriority != NULL) {
    TCB_Ring_t *head = Lowpriority;
    TCB_Ring_t *tail = Lowpriority;
    while (tail->next != head) {
      if (tail->next->priority > head->priority) {
        break;
      }
      tail = tail->next;
    }

    if (tail->next == head) {
      Lowpriority = NULL;
    } else {
      Lowpriority = tail->next;
      detachRingFromRing(head, tail);
    }
    Ready = head;
    current_tcb = Ready;
  } else {
    // 就绪态任务为空，切换到idle任务
    if (IdleTCB.StackPointer == NULL) {
      IdleTCB.StackPointer = idle_stack + sizeof(idle_stack);
      IdleTCB.priority = 255; // 最低优先级
      IdleTCB.ID = 0xFFFFFFFF;
      InitTaskStack(&IdleTCB, idle_task, NULL);
    }
    current_tcb = &IdleTCB;
#if (CPU_USAGE_DETECTION == 1)
    cpu_unusage++;
#endif
  }
  ExitCritical(priMask);
}

TCB_Ring_t *SchedulerGetCurrent_TCB() { return current_tcb; }

void Scheduler_Suspend(TCB_Ring_t *tcb) {
  uint32_t priMask = EnterCritical();
  TCB_Ring_t **target = isTCB_Exit(tcb);
  if (target == NULL || target == &Suspended) {
    ExitCritical(priMask);
    return;
  }
  // 从当前所在队列中摘除
  if (*target == tcb && (*target)->next == *target) {
    // 单节点环，直接清空队列头
    *target = NULL;
  } else {
    if (*target == tcb)
      *target = tcb->next;
    detachNodeFromRing(tcb);
  }

  // 加入 Suspended
  if (Suspended == NULL)
    Suspended = tcb;
  else
    RingMerge(Suspended, tcb);
  ExitCritical(priMask);
  os_yield();
}

// 将任务加入挂起状态
void ThreadSuspend(Thread_t *thread) {
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *node;
  if (thread == NULL) {
    if (current_tcb == NULL) {
      ExitCritical(priMask);
      return;
    }
    node = current_tcb;
  } else
    node = threadToTCB(thread);
  ExitCritical(priMask);
  Scheduler_Suspend(node);
}

bool Scheduler_Detach(TCB_Ring_t *tcb) {
  TCB_Ring_t **target;
  if (tcb == NULL)
    return false;
  else
    target = isTCB_Exit(tcb);
  if (target != &Suspended && target != &Blocked) {
    return false;
  }
  Scheduler_SuspendToReady(tcb);
  if (is_os_running == false) // 首次初始化：复用裸机剩余栈空间作为主线程任务栈
  {
    SchedulerStart();
    current_tcb = &MainTask;
    /* 触发 PendSV：保存 MainTask 上下文，切换到 Ready 任务 */
    os_yield();
  }
  return true;
}

bool ThreadDetach(Thread_t *thread) {
  uint32_t priMask = EnterCritical();
  if (thread == NULL || thread->ID == 0) {
    ExitCritical(priMask);
    return false;
  }
  bool res = Scheduler_Detach(threadToTCB(thread));
  ExitCritical(priMask);
  return res;
}

bool Scheduler_Join(TCB_Ring_t *tcb) {
  uint32_t priMask = EnterCritical();

  // 防止自己 Join 自己导致死锁
  if (tcb == current_tcb) {
    ExitCritical(priMask);
    return false;
  }

  TCB_Ring_t **target = isTCB_Exit(tcb);
  if (target == NULL) {
    // 线程不存在于任何队列（可能已经结束被释放了）
    ExitCritical(priMask);
    return false;
  }

  // 如果目标线程在挂起队列中，先将其移动到就绪队列
  if (target == &Suspended) {
    Scheduler_SuspendToReady(tcb);
    if (is_os_running == false) {
      SchedulerStart();
      current_tcb = &MainTask;
    }
  }
  // 否则目标线程已经在 Ready/Blocked/Lowpriority 中（已在运行），
  // 不需要移动，只需将当前线程挂在目标线程的 suspended 链表上等待。

  tcb->suspended = current_tcb;
  ExitCritical(priMask);
  // 直接挂起当前任务等待子线程运行结束
  ThreadSuspend(NULL);
  return true;
}

bool ThreadJoin(Thread_t *thread) {
  if (thread == NULL || thread->ID == 0)
    return false;
  return Scheduler_Join(threadToTCB(thread));
}

void Scheduler_SetPriority(TCB_Ring_t *tcb, uint32_t priority) {
  uint32_t priMask = EnterCritical();
  TCB_Ring_t **target = isTCB_Exit(tcb);
  if (target == NULL) {
    ExitCritical(priMask);
    return;
  }
  if (tcb->priority == priority) {
    ExitCritical(priMask);
    return;
  }

  // 从原队列摘除
  if (*target == tcb && (*target)->next == *target) {
    *target = NULL;
  } else {
    if (*target == tcb)
      *target = tcb->next;
    detachNodeFromRing(tcb);
  }

  tcb->priority = priority;

  // 根据当前状态，重新放回对应的队列
  if (target == &Suspended) {
    if (Suspended == NULL)
      Suspended = tcb;
    else
      RingMerge(Suspended, tcb);
  } else if (target == &Blocked) {
    toBlocked(tcb);
  } else {
    // 原来在就绪态或者低优先级态
    // 根据新优先级决定放入 Ready 还是 Lowpriority
    if (Ready == NULL) {
      Ready = tcb;
    } else if (priority < Ready->priority) {
      // 新优先级更高 (值越小优先级越高)
      if (Lowpriority == NULL)
        Lowpriority = Ready;
      else
        toLowpriority(Ready);
      Ready = tcb;
    } else if (priority == Ready->priority) {
      RingMerge(Ready, tcb);
    } else {
      // 新优先级更低
      toLowpriority(tcb);
    }
  }
  ExitCritical(priMask);
}

void ThreadSetPriority(Thread_t *thread, uint32_t priority) {
  uint32_t priMask = EnterCritical();
  if (is_os_running == false) {
    ExitCritical(priMask);
    return;
  }
  TCB_Ring_t *node;
  if (thread == NULL) {
    node = current_tcb;
  } else {
    node = threadToTCB(thread);
  }
  Scheduler_SetPriority(node, priority);
  ExitCritical(priMask);
}

uint32_t Scheduler_GetPriority(TCB_Ring_t *tcb) { return tcb->priority; }

uint32_t ThreadGetPriority(Thread_t *thread) {
  uint32_t priMask = EnterCritical();
  uint32_t priority = UINT32_MAX;
  if (is_os_running == true) {
    TCB_Ring_t *node;
    if (thread == NULL)
      node = current_tcb;
    else
      node = threadToTCB(thread);

    if (isTCB_Exit(node) != NULL)
      priority = node->priority;
  }
  ExitCritical(priMask);
  return priority;
}