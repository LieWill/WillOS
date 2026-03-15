#include "coordinator.h"
#include "WillOS.h"
#include "Will_Type.h"
#include "scheduler.h"
#include <stdint.h>

extern void os_yield(void);

extern uint8_t isr_stack[ISR_STACK_SIZE];

#define NULL ((void *)0)

// 判断当前是不是在使用用户栈
static inline uint32_t is_UsingPsp(void) {
  uint32_t ctrl;
  __asm volatile("MRS %0, CONTROL" : "=r"(ctrl));
  return (ctrl & (1U << 1)); // CONTROL[1]==1 → PSP
}

// 加入等待队列，按照优先级从高到低排序
static uint32_t mutex_to_wait(mutex_t *m, TCB_Ring_t *block) {
  uint32_t priority = block->priority;
  TCB_Ring_t *getter = m->getter;
  if (getter == NULL)
    m->getter = block;
  else if (getter->priority > priority) {
    block->suspended = getter;
    m->getter = block;
  } else {
    for (;;) {
      TCB_Ring_t *next = getter->suspended;
      if (next == NULL || next->priority > priority) {
        getter->suspended = block;
        block->suspended = next;
        break;
      }
      getter = next;
    }
    priority = getter->priority;
  }
  return priority;
}

static uint32_t mutex_out_wait(mutex_t *m, TCB_Ring_t *block) {
  uint32_t priority = UINT32_MAX;
  TCB_Ring_t *getter = m->getter;
  if (getter != NULL) {
    if (getter == block) {
      getter = block->suspended;
      if (getter != NULL)
        priority = getter->priority;
      m->getter = getter;
    } else {
      for (;;) {
        TCB_Ring_t *next = getter->suspended;
        if(next == NULL)
          break;
        if(next == block)
        {
          getter->suspended = next->suspended;
          break;
        }
        getter = next;
      }
      priority = ((TCB_Ring_t*)(m->getter))->priority;
    }
  }
  return priority;
}

void mutex_lock(mutex_t *m) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *current = SchedulerGetCurrent_TCB();
  TCB_Ring_t *owner = m->owner;
  // 锁没有拥有者
  if (owner == NULL || owner == current) {
    m->owner = current;
    m->priority = current->priority;
    ExitCritical(priMask);
  } else // 锁有拥有者，挂起等待
  {
    TCB_Ring_t *suspend = current->suspended;
    uint32_t priority = mutex_to_wait(m, current);
    if(priority < owner->priority)
      Scheduler_SetPriority(owner, priority);
    ExitCritical(priMask);
    Scheduler_Suspend(SchedulerGetCurrent_TCB());
    priMask = EnterCritical();
    current->suspended = suspend;
    ExitCritical(priMask);
  }
}

bool mutex_timelock(mutex_t *m, uint32_t timeout) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *current = SchedulerGetCurrent_TCB();
  struct TaskControlBlock *suspend = current->suspended;
  TCB_Ring_t *owner = m->owner;
  // 锁没有拥有者
  if (owner == NULL || owner == current) {
    m->owner = current;
    m->priority = current->priority;
    ExitCritical(priMask);
  } else {
    TCB_Ring_t *node = m->getter;
    if (owner->priority > current->priority) 
      Scheduler_SetPriority(owner, current->priority);
    if (node == NULL)
      m->getter = current;
    else {
      while (node->suspended != NULL)
        node = node->suspended;
      node->suspended = current;
      node->suspended->mutex = m;
    }
    ExitCritical(priMask);
    ThreadSleep(timeout);
    priMask = EnterCritical();
    ExitCritical(priMask);
  }
  priMask = EnterCritical();
  if (m->owner == current) { // 成功拥有锁
    current->suspended = suspend;
    ExitCritical(priMask);
    return true;
  }
  // TODO
  else // 超时退出
  {
    uint32_t priority = mutex_out_wait(m,  current);
    if(priority > m->priority)
      priority = m->priority;
    Scheduler_SetPriority(current, priority);
    current->suspended = suspend;
    ExitCritical(priMask);
    return false;
  }
}

bool mutex_trylock(mutex_t *m) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *current = SchedulerGetCurrent_TCB();
  if (m->owner == NULL || m->owner == current) {
    m->owner = current;
    m->priority = current->priority;
    ExitCritical(priMask);
    return true;
  } else {
    ExitCritical(priMask);
    return false;
  }
}

void mutex_unlock(mutex_t *m) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *current = SchedulerGetCurrent_TCB();
  if (m->owner != current) // 没有获取锁，直接退出
  {
    ExitCritical(priMask);
    return;
  }
  TCB_Ring_t *getter = m->getter;
  m->owner = getter;
  if (getter != NULL) {
    TCB_Ring_t *owner = m->owner;
    Scheduler_Detach(m->getter);
    m->getter = getter->suspended;
    owner->suspended = NULL;
    owner->mutex = m;
    m->priority = owner->priority;
  }
  Scheduler_SetPriority(current, m->priority);
  ExitCritical(priMask);
}

void condition_wait(condition_t *c, mutex_t *m) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  if (m != NULL)
    mutex_unlock(m);
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *current = SchedulerGetCurrent_TCB();
  TCB_Ring_t *suspend = current->suspended;
  if (c->wait == NULL) {
    c->wait = current;
    current->mutex = c;
  } else {
    TCB_Ring_t *node = c->wait;
    while (node->suspended != NULL)
      node = node->suspended;
    node->suspended = current;
    current->mutex = c;
  }
  ExitCritical(priMask);
  Scheduler_Suspend(SchedulerGetCurrent_TCB()); // 挂起，等待信号唤醒
  current->suspended = suspend;
  if (m != NULL)
    mutex_lock(m);
}

bool condition_timewait(condition_t *c, mutex_t *m, uint32_t timeout) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  if (m != NULL)
    mutex_unlock(m);
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *current = SchedulerGetCurrent_TCB();
  TCB_Ring_t *suspend = current->suspended;
  if (c->wait == NULL) {
    c->wait = current;
    current->mutex = c;
  } else {
    TCB_Ring_t *node = c->wait;
    while (node->suspended != NULL)
      node = node->suspended;
    node->suspended = current;
    current->mutex = c;
  }
  ExitCritical(priMask);
  ThreadSleep(timeout);
  priMask = EnterCritical();
  if (m != NULL)
    mutex_lock(m);

  TCB_Ring_t *node = c->wait;
  if (node == current) {
    c->wait = current->suspended;
    current->suspended = NULL;
    current->mutex = NULL;
    ExitCritical(priMask);
    return false;
  } else if (node != NULL) {
    TCB_Ring_t *next = node->suspended;
    while (next != NULL) {
      if (next == current) {
        node->suspended = next->suspended;
        current->mutex = NULL;
        current->suspended = suspend;
        ExitCritical(priMask);
        return false;
      }
      node = next;
      next = next->suspended;
    }
  }
  current->suspended = suspend;
  ExitCritical(priMask);
  return true;
}

void condition_signal(condition_t *c) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *waiter = c->wait;
  if (waiter != NULL) {
    c->wait = waiter->suspended;
    waiter->suspended = NULL;
    waiter->mutex = NULL;
    Scheduler_Detach(waiter);
  }
  ExitCritical(priMask);
}

void condition_broadcast(condition_t *c) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  TCB_Ring_t *waiter = c->wait;
  while (waiter != NULL) {
    TCB_Ring_t *node = waiter;
    waiter = waiter->suspended;
    node->suspended = NULL;
    node->mutex = NULL;
    Scheduler_Detach(node);
  }
  c->wait = NULL;
  ExitCritical(priMask);
}

void barrier_wait(barrier_t *b) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  if (b->waiter_num <= 1) {
    ExitCritical(priMask);
    condition_broadcast(&b->cond);
  } else {
    b->waiter_num--;
    ExitCritical(priMask);
    condition_wait(&b->cond, NULL);
  }
}

bool barrier_timewait(barrier_t *b, uint32_t timeout) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  uint32_t priMask = EnterCritical();
  if (b->waiter_num <= 1) {
    ExitCritical(priMask);
    condition_broadcast(&b->cond);
    return true;
  } else {
    b->waiter_num--;
    ExitCritical(priMask);
    return condition_timewait(&b->cond, NULL, timeout);
  }
}

// 等待计数减为 0
void latch_wait(latch_t *latch) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  if (latch->num_to_wait != 0) {
    ExitCritical(priMask);
    condition_wait(&latch->cond, NULL);
  } else
    ExitCritical(priMask);
}

// 超时等待
bool latch_timewait(latch_t *latch, uint32_t timeout) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  uint32_t priMask = EnterCritical();
  if (latch->num_to_wait != 0) {
    ExitCritical(priMask);
    return condition_timewait(&latch->cond, NULL, timeout);
  } else {
    ExitCritical(priMask);
    return true;
  }
}

// 计数减 1
void latch_countdown(latch_t *latch) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  if (latch->num_to_wait != 0) {
    latch->num_to_wait--;
    if (latch->num_to_wait == 0) {
      ExitCritical(priMask);
      condition_broadcast(&latch->cond);
    } else
      ExitCritical(priMask);
  } else
    ExitCritical(priMask);
}

// 尝试等待（非阻塞）
bool latch_trywait(latch_t *latch) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  uint32_t priMask = EnterCritical();
  if (latch->num_to_wait != 0) {
    ExitCritical(priMask);
    return false;
  } else {
    ExitCritical(priMask);
    return true;
  }
}

// 等待信号量（计数减 1，若为 0 则阻塞）。
void semaphore_wait(Semaphore_t *sem) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  if (sem->count == 0) // 信号量计数值不足，阻塞
  {
    ExitCritical(priMask);
    condition_wait(&sem->cond, NULL);
  } else {
    sem->count--;
    ExitCritical(priMask);
  }
}

// 释放信号量（计数加 1，唤醒等待线程）。
void semaphore_post(Semaphore_t *sem) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  if (sem->capacity > sem->count) // 计数值未满
  {
    sem->count++;
    ExitCritical(priMask);
    // 唤醒等待的线程
    condition_signal(&sem->cond);
  } else
    ExitCritical(priMask);
}

// 尝试等待信号量（非阻塞）。
bool semaphore_trywait(Semaphore_t *sem) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  uint32_t priMask = EnterCritical();
  if (sem->count == 0) // 信号量计数值不足，阻塞
  {
    ExitCritical(priMask);
    return false;
  } else {
    sem->count--;
    ExitCritical(priMask);
    return true;
  }
}

bool semaphore_timewait(Semaphore_t *sem, uint32_t timeout) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  uint32_t priMask = EnterCritical();
  if (sem->count == 0) // 信号量计数值不足，阻塞
  {
    ExitCritical(priMask);
    return condition_timewait(&sem->cond, NULL, timeout);
  } else {
    sem->count--;
    ExitCritical(priMask);
    return true;
  }
}

// 等待事件触发
void event_wait(event_t *event) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  if (event->state == false) {
    ExitCritical(priMask);
    condition_wait(&event->cond, NULL);
  } else
    ExitCritical(priMask);
}

// 触发事件
void event_set(event_t *event) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  event->state = true;
  ExitCritical(priMask);
  condition_broadcast(&event->cond);
}

// 重置事件
void event_reset(event_t *event) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return;
  uint32_t priMask = EnterCritical();
  event->state = false;
  ExitCritical(priMask);
}
// 尝试等待事件
bool event_trywait(event_t *event) {
  uint32_t priMask = EnterCritical();
  if (event->state == false) {
    ExitCritical(priMask);
    return false;
  } else {
    ExitCritical(priMask);
    return true;
  }
}

bool event_timewait(event_t *event, uint32_t timeout) {
  if (!is_UsingPsp()) // 不是在用户栈，不可以使用同步互斥原语
    return false;
  uint32_t priMask = EnterCritical();
  if (event->state == false) {
    ExitCritical(priMask);
    return condition_timewait(&event->cond, NULL, timeout);
  } else {
    ExitCritical(priMask);
    return true;
  }
}