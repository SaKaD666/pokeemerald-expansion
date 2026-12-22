#ifndef GUARD_TASK_H
#define GUARD_TASK_H

#define HEAD_SENTINEL 0xFE
#define TAIL_SENTINEL 0xFF
#define TASK_NONE TAIL_SENTINEL

#define NUM_TASKS 16
#ifdef VER_64BIT
#define NUM_TASK_DATA 32
#else
#define NUM_TASK_DATA 16
#endif

typedef void (*TaskFunc)(u8 taskId);

struct Task
{
    TaskFunc func;
    bool8 isActive;
    u8 prev;
    u8 next;
    u8 priority;
#ifdef VER_64BIT
    s16 data[NUM_TASK_DATA] __attribute__((aligned(8)));
#else
    s16 data[NUM_TASK_DATA];
#endif
};

extern struct Task gTasks[];

void ResetTasks(void);
u8 CreateTask(TaskFunc func, u8 priority);
void DestroyTask(u8 taskId);
void RunTasks(void);
void TaskDummy(u8 taskId);
void SetTaskFuncWithFollowupFunc(u8 taskId, TaskFunc func, TaskFunc followupFunc);
void SwitchTaskToFollowupFunc(u8 taskId);
bool8 FuncIsActiveTask(TaskFunc func);
u8 FindTaskIdByFunc(TaskFunc func);
void SetWordTaskArg(u8 taskId, u8 dataElem, u32 value);
u32 GetWordTaskArg(u8 taskId, u8 dataElem);
void SetPtrTaskArg(u8 taskId, u8 dataElem, const void *value);
void *GetPtrTaskArg(u8 taskId, u8 dataElem);

#endif // GUARD_TASK_H
