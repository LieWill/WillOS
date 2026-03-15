# WillOS - 轻量级实时操作系统

## 项目简介

WillOS 是一个基于 ARM Cortex-M 架构的轻量级实时操作系统，专为嵌入式系统设计。它提供了线程管理、同步原语、内存管理等核心功能，适用于资源受限的嵌入式设备。

## 主要特性

- **线程管理**：支持多线程创建、删除、挂起和唤醒
- **优先级调度**：基于优先级的抢占式调度
- **同步原语**：包括互斥锁、条件变量、屏障、门闩、信号量和事件
- **内存管理**：工业级动态内存分配和释放，支持内存块合并与原位扩充
- **模块化构建**：提供 `kernel.mk` 插件化 Makefile，集成极其简便
- **低资源占用**：适用于资源受限的嵌入式设备

## 系统架构

WillOS 采用分层架构设计，主要包含以下模块：

1. **核心调度器 (Scheduler)**：负责线程的调度和管理
2. **同步协调器 (Coordinator)**：提供各种同步原语，内置优先级继承机制
3. **内存分配器 (Allocator)**：管理动态内存，支持碎片回收
4. **底层架构 (Context)**：硬件级别的上下文切换与 FPU 管理

### 系统架构图

```
┌─────────────────────────────────────────────────────────────┐
│                        应用层                              │
├─────────────────────────────────────────────────────────────┤
│                    系统调用接口                             │
├─────────────────────────────────────────────────────────────┤
│  ┌───────────────┐  ┌───────────────┐  ┌───────────────┐   │
│  │  调度器模块    │  │  协调器模块    │  │  内存分配器    │   │
│  └───────────────┘  └───────────────┘  └───────────────┘   │
├─────────────────────────────────────────────────────────────┤
│                    硬件抽象层                              │
└─────────────────────────────────────────────────────────────┘
```

### 内存布局

WillOS 的内存布局如下：

1. **代码段**：存放程序代码
2. **数据段**：存放全局变量和静态变量
3. **BSS 段**：存放未初始化的全局变量
4. **堆**：动态内存分配区域，从 BSS 段结束后开始
5. **栈**：线程栈和中断栈

### 上下文切换机制

WillOS 使用 PendSV 异常进行上下文切换，具体流程如下：

1. 当需要进行上下文切换时，设置 PendSV 异常标志
2. 处理器在适当的时候响应 PendSV 异常
3. 在 PendSV 异常处理函数中，保存当前线程的上下文
4. 恢复下一个线程的上下文
5. 返回到新的线程继续执行

### 中断处理

WillOS 使用 MSP（主栈指针）处理中断，具体特点如下：

1. 中断处理函数使用 MSP 作为栈指针
2. 中断处理期间，系统会暂时禁用任务调度
3. 中断处理完成后，系统会检查是否需要进行任务调度
4. 中断栈大小可通过 `ISR_STACK_SIZE` 配置

## 目录结构

```
├── WillOS/            # RTOS 核心代码
│   ├── Inc/           # 头文件
│   │   ├── WillOS.h       # 系统核心配置
│   │   ├── Will_Type.h    # 内核对象类型定义
│   │   ├── allocator.h    # 分配器接口
│   │   ├── coordinator.h  # 协作器接口
│   │   └── scheduler.h    # 调度器接口
│   ├── Src/           # 源文件
│   │   ├── allocator.c    # 内存分配器实现 (v2.0)
│   │   ├── contex.s       # ARM 汇编上下文切换与 FPU 处理
│   │   ├── coordinator.c  # 同步原语与优先级继承实现
│   │   └── scheduler.c    # 调度算法与任务管理实现
│   └── kernel.mk      # 插件化构建脚本
├── Core/              # 应用层核心逻辑
├── docx/              # 核心机理深度解析文档 (Newbie 系列)
└── README.md          # 项目说明
```

## 核心模块

### 1. 调度器 (Scheduler)

调度器负责线程的创建、管理和调度，支持基于优先级的抢占式调度。

**主要功能**：
- 线程创建：`ThreadCreate`
- 线程删除：`ThreadDelete`
- 线程挂起：`ThreadSuspend`
- 线程唤醒：`ThreadDetach`
- 线程等待：`ThreadJoin`
- 线程让步：`ThreadYield`
- 线程休眠：`ThreadSleep`
- 获取线程ID：`ThreadGetId`

**ThreadDetach 和 ThreadJoin 机制**：

- **ThreadDetach**：将线程从挂起状态唤醒并加入就绪队列，是启动线程的关键函数。当调用 `ThreadCreate` 创建线程后，线程处于挂起状态，需要调用 `ThreadDetach` 来启动线程。此外，`ThreadDetach` 还会在首次调用时初始化操作系统，设置主任务并启动调度器。

- **ThreadJoin**：等待指定线程执行完成。调用 `ThreadJoin` 的线程会被挂起，直到目标线程执行完毕后才会被唤醒。这是实现线程同步的重要机制，确保主线程或其他线程能够等待某个线程完成后再继续执行。

**调度策略**：
- 就绪态任务按优先级排序
- 高优先级任务抢占低优先级任务
- 相同优先级任务轮转调度
- 阻塞态任务按唤醒时间排序

### 2. 同步协调器 (Coordinator)

协调器提供各种同步原语，用于线程间的通信和同步。

**主要同步原语**：

- **互斥锁 (Mutex)**：
  - `mutex_lock`：获取锁
  - `mutex_unlock`：释放锁
  - `mutex_trylock`：尝试获取锁
  - `mutex_timelock`：超时获取锁

- **条件变量 (Condition)**：
  - `condition_wait`：等待条件
  - `condition_signal`：唤醒一个等待线程
  - `condition_broadcast`：唤醒所有等待线程
  - `condition_timewait`：超时等待条件

- **屏障 (Barrier)**：
  - `barrier_wait`：等待所有线程到达屏障
  - `barrier_timewait`：超时等待屏障

- **门闩 (Latch)**：
  - `latch_wait`：等待计数减为0
  - `latch_countdown`：计数减1
  - `latch_trywait`：尝试等待
  - `latch_timewait`：超时等待

- **信号量 (Semaphore)**：
  - `semaphore_wait`：等待信号量
  - `semaphore_post`：释放信号量
  - `semaphore_trywait`：尝试等待信号量
  - `semaphore_timewait`：超时等待信号量

- **事件 (Event)**：
  - `event_wait`：等待事件触发
  - `event_set`：触发事件
  - `event_reset`：重置事件
  - `event_trywait`：尝试等待事件
  - `event_timewait`：超时等待事件

### 3. 内存分配器 (Allocator)

内存分配器负责动态内存的分配和释放，支持内存块合并。

**主要功能**：
- 内存分配：`kmalloc`
- 内存重分配：`krealloc`
- 内存释放：`kfree`
- 获取内存块大小：`kBlockSize`
- 获取剩余内存：`getRemainingBytes`
- 获取已分配内存：`getAllocatedBytes`
- 内存合法性检查：`kIsBlockFeasible`

**内存管理策略**：
- 使用空闲块链表管理可用内存
- 支持内存块合并，减少内存碎片
- 32位内存对齐，适用于 Cortex-M 架构

### 环境要求

- ARM Cortex-M 系列微控制器 (Cortex-M3/M4/M7 等)
- GCC ARM Toolchain
- Make 构建系统

### 快速集成 (Makefile)

WillOS 提供了一个简单的集成方案。你只需要在你的主 Makefile 中包含 `WillOS/kernel.mk` 即可：

```makefile
# 在你的 Makefile 适当位置加入
include WillOS/kernel.mk
```

`kernel.mk` 会自动完成以下工作：
1. 将 `WillOS/Src` 下的所有源文件添加到 `C_SOURCES` 和 `ASM_SOURCES`。
2. 将 `WillOS/Inc` 添加到 `C_INCLUDES` 包含路径。

### 基本使用示例

#### 1. 初始化系统

在 `main` 函数中，首先创建线程，然后启动调度器。

```c
#include "scheduler.h"

// 线程函数
void task1(void *arg) {
    for(int i = 0; i < 5; i++) {
        // 线程任务
        ThreadSleep(1000); // 休眠 1 秒
    }
    // 线程执行完毕后会自动删除
}

int main(void) {
    // 初始化硬件
    SystemInit();
    
    // 创建线程
    Thread_t thread1 = {
        .StackSize = 1024,  // 栈大小
        .priority = 5       // 优先级
    };
    ThreadCreate(&thread1, task1, NULL);
    
    // 启动线程 - ThreadDetach 会将线程从挂起状态唤醒并加入就绪队列
    // 首次调用时还会初始化操作系统，设置主任务并启动调度器
    ThreadDetach(&thread1);
    
    // 等待线程执行完成 - ThreadJoin 会挂起当前线程，直到目标线程执行完毕
    ThreadJoin(&thread1);
    
    while(1) {
        // 主线程任务
    }
}
```

#### 2. 使用同步原语

```c
#include "coordinator.h"

// 互斥锁示例
mutex_t mutex = MUTEX_INIT;

void task(void *arg) {
    mutex_lock(&mutex);
    // 临界区
    mutex_unlock(&mutex);
}

// 信号量示例
Semaphore_t semaphore = SEMAPHORE_INIT(1);

void task(void *arg) {
    semaphore_wait(&semaphore);
    // 访问共享资源
    semaphore_post(&semaphore);
}
```

#### 3. 使用内存分配

```c
#include "allocator.h"

void task(void *arg) {
    // 分配内存
    void *ptr = kmalloc(100);
    if (ptr) {
        // 使用内存
        kfree(ptr); // 释放内存
    }
}
```

## 系统配置

### 配置参数

在 `WillOS.h` 文件中可以配置以下参数：

- `MAIN_TASK_PARORITY`：主线程的优先级
- `ISR_STACK_SIZE`：中断处理函数的栈大小

### 内存配置

内存分配器会自动使用 BSS 段结束后的空间作为堆，无需额外配置。

## 注意事项

1. **线程栈大小**：创建线程时需要合理设置栈大小，避免栈溢出
2. **优先级设置**：优先级值越小，优先级越高
3. **内存管理**：使用完内存后要及时释放，避免内存泄漏
4. **同步原语**：正确使用同步原语，避免死锁
5. **中断处理**：中断处理函数应尽量简短，避免在中断中使用阻塞操作
6. **ThreadDetach 使用**：
   - 每个创建的线程都需要调用 `ThreadDetach` 来启动
   - 首次调用 `ThreadDetach` 会初始化操作系统，设置主任务并启动调度器
   - 只能对处于挂起状态的线程调用 `ThreadDetach`
7. **ThreadJoin 使用**：
   - 只能对处于挂起状态的线程调用 `ThreadJoin`
   - 调用 `ThreadJoin` 的线程会被挂起，直到目标线程执行完毕
   - 避免在持有互斥锁时调用 `ThreadJoin`，可能导致死锁

## 测试

项目包含以下测试文件：

- `test_allocator_cycle.c`：内存分配器测试，测试内存分配、释放和内存块合并等功能
- `test_coordinator_scheduler.c`：协调器和调度器测试，测试线程管理和同步原语等功能

### 测试内容

#### 调度器测试
- 线程创建和启动
- 线程让步（ThreadYield）
- 线程等待（ThreadJoin）
- 线程删除（ThreadDelete）
- 线程挂起（ThreadSuspend）
- 线程休眠（ThreadSleep）
- 临界区保护

#### 协调器测试
- 互斥锁（Mutex）
- 条件变量（Condition Variable）
- 屏障（Barrier）
- 信号量（Semaphore）
- 门闩（Latch）
- 事件（Event）

### 运行测试

1. 编译项目：
   ```bash
   make
   ```

2. 烧录到目标设备或在 QEMU 中运行

3. 查看串口输出，测试结果会通过 UART 打印出来

### 测试结果

测试通过后，会在串口终端看到类似以下输出：

```
========================================
=== 调度器 API 单元测试开始 ===
========================================

[主线程] 当前线程 ID: 1342177280

[主线程] --- 测试临界区 ---
[主线程] 进入临界区 (掩码: 0x0)
[主线程] 退出临界区

[主线程] --- 测试添加任务与让出 CPU ---
[任务 1] 已启动。ID: 1342179328, 参数: 42
[任务 1] 让出 CPU...
[任务 2] 已启动。ID: 1342181376
[任务 2] 让出 CPU...
[任务 1] 让出 CPU...
[任务 2] 让出 CPU...
[任务 1] 让出 CPU...
[任务 2] 让出 CPU...
[任务 1] 等待 500ms...
[任务 2] 等待 500ms...
[任务 2] 运行结束。
[任务 1] 运行结束。
[主线程] 任务 1 和 2 均已执行完。让出次数: 3, 3

...

所有测试均已通过 (Test completed!)
```
