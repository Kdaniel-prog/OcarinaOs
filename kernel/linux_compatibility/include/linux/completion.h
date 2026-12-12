/* linux/completion.h — one-shot (or counted) completion events. */
#pragma once
#include <linux/wait.h>

struct completion {
    unsigned int done;
    struct wait_queue_head wait;
};

#define COMPLETION_INITIALIZER(work) { 0, __WAIT_QUEUE_HEAD_INITIALIZER((work).wait) }
#define DECLARE_COMPLETION(work) struct completion work = COMPLETION_INITIALIZER(work)
#define DECLARE_COMPLETION_ONSTACK(work) DECLARE_COMPLETION(work)

static inline void init_completion(struct completion *completion)
{
    completion->done = 0;
    init_waitqueue_head(&completion->wait);
}

static inline void reinit_completion(struct completion *completion)
{
    completion->done = 0;
}

void complete(struct completion *completion);
void complete_all(struct completion *completion);
void wait_for_completion(struct completion *completion);
unsigned long wait_for_completion_timeout(struct completion *completion, unsigned long timeout);
bool try_wait_for_completion(struct completion *completion);
bool completion_done(struct completion *completion);

static inline int wait_for_completion_interruptible(struct completion *completion)
{
    wait_for_completion(completion);
    return 0;
}

static inline int wait_for_completion_killable(struct completion *completion)
{
    wait_for_completion(completion);
    return 0;
}

static inline long wait_for_completion_interruptible_timeout(struct completion *completion, unsigned long timeout)
{
    return wait_for_completion_timeout(completion, timeout);
}
