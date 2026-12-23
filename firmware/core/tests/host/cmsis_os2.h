// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// CMSIS-RTOS2 for the host tests: the types and calls a module under test
// uses, declared here and defined by the test, which runs one thread.
#pragma once
#include <stdint.h>

typedef enum { osOK = 0, osError = -1, osErrorTimeout = -2, osErrorResource = -3, osErrorParameter = -4 } osStatus_t;
typedef enum { osTimerOnce = 0, osTimerPeriodic = 1 } osTimerType_t;
typedef int32_t osPriority_t;   // console.h names it in a callback's type

typedef void *osMutexId_t;
typedef void *osSemaphoreId_t;
typedef void *osTimerId_t;
typedef void (*osTimerFunc_t)(void *argument);

typedef struct { const char *name; uint32_t attr_bits; } osMutexAttr_t;
#define osMutexRecursive   0x00000001U
#define osMutexPrioInherit 0x00000002U
typedef struct { const char *name; } osSemaphoreAttr_t;
typedef struct { const char *name; uint32_t attr_bits; void *cb_mem; uint32_t cb_size; } osTimerAttr_t;

typedef void *osMessageQueueId_t;
typedef void *osThreadId_t;
typedef void (*osThreadFunc_t)(void *argument);
typedef struct { const char *name; } osMessageQueueAttr_t;
typedef struct { const char *name; uint32_t attr_bits; uint32_t stack_size; osPriority_t priority; } osThreadAttr_t;
#define osThreadDetached      0U
#define osPriorityAboveNormal 32

#define osWaitForever 0xFFFFFFFFU

int32_t osKernelLock(void);
int32_t osKernelRestoreLock(int32_t lock);
uint32_t osKernelGetTickCount(void);
uint32_t osKernelGetTickFreq(void);
osMutexId_t osMutexNew(const osMutexAttr_t *attr);
osStatus_t osMutexAcquire(osMutexId_t mutex, uint32_t timeout);
osStatus_t osMutexRelease(osMutexId_t mutex);
osSemaphoreId_t osSemaphoreNew(uint32_t max_count, uint32_t initial_count, const osSemaphoreAttr_t *attr);
osStatus_t osSemaphoreAcquire(osSemaphoreId_t semaphore, uint32_t timeout);
osStatus_t osSemaphoreRelease(osSemaphoreId_t semaphore);
osTimerId_t osTimerNew(osTimerFunc_t func, osTimerType_t type, void *argument, const osTimerAttr_t *attr);
osStatus_t osTimerStart(osTimerId_t timer, uint32_t ticks);
osStatus_t osTimerStop(osTimerId_t timer);
uint32_t osTimerIsRunning(osTimerId_t timer);
osStatus_t osTimerDelete(osTimerId_t timer);
osMessageQueueId_t osMessageQueueNew(uint32_t msg_count, uint32_t msg_size, const osMessageQueueAttr_t *attr);
osStatus_t osMessageQueuePut(osMessageQueueId_t queue, const void *msg, uint8_t prio, uint32_t timeout);
osStatus_t osMessageQueueGet(osMessageQueueId_t queue, void *msg, uint8_t *prio, uint32_t timeout);
uint32_t osMessageQueueGetCount(osMessageQueueId_t queue);
osThreadId_t osThreadNew(osThreadFunc_t func, void *argument, const osThreadAttr_t *attr);
