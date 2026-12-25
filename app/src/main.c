/* SPDX-License-Identifier: Apache-2.0 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define WORKER_STACK_SIZE 1024
#define WORKER_PRIORITY 5

K_SEM_DEFINE(work_ready, 0, 1);

static void worker(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;) {
		k_sem_take(&work_ready, K_FOREVER);
		printk("worker: received semaphore\n");
	}
}

K_THREAD_DEFINE(worker_id, WORKER_STACK_SIZE, worker, NULL, NULL, NULL,
		WORKER_PRIORITY, 0, 0);

int main(void)
{
	printk("architecture lab: main\n");

	for (;;) {
		k_sleep(K_MSEC(1000));
		printk("main: give semaphore\n");
		k_sem_give(&work_ready);
	}

	return 0;
}
