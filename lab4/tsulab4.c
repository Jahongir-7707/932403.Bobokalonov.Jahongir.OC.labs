// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/random.h>
#include <linux/semaphore.h>
#include <linux/workqueue.h>

#define JOB_COUNT 4U
#define MAX_ACTIVE 2U
#define MIN_STAGES 2U
#define MAX_STAGES 4U
#define MIN_DELAY_MS 1000U
#define MAX_DELAY_MS 1500U

struct lab_job {
	struct work_struct work;
	unsigned int id;
	unsigned int stages;
	unsigned int delay_ms;
};

static struct workqueue_struct *lab_queue;
static struct lab_job jobs[JOB_COUNT];
static struct semaphore active_slots;

static void run_job(struct work_struct *work)
{
	const struct lab_job *job = container_of(work, struct lab_job, work);
	unsigned int stage;

	/* Keep the execution limit global, including on NUMA systems. */
	down(&active_slots);
	for (stage = 1; stage <= job->stages; ++stage) {
		pr_info("job %u: stage %u/%u (%u ms)\n",
			job->id, stage, job->stages, job->delay_ms);
		msleep(job->delay_ms);
	}
	pr_info("job %u: finished\n", job->id);
	up(&active_slots);
}

static int __init tsulab4_init(void)
{
	unsigned int i;

	lab_queue = alloc_workqueue("tsulab4_wq", WQ_UNBOUND, MAX_ACTIVE);
	if (!lab_queue)
		return -ENOMEM;

	sema_init(&active_slots, MAX_ACTIVE);
	for (i = 0; i < JOB_COUNT; ++i) {
		struct lab_job *job = &jobs[i];

		job->id = i + 1;
		job->stages = MIN_STAGES +
			get_random_u32() % (MAX_STAGES - MIN_STAGES + 1);
		job->delay_ms = MIN_DELAY_MS +
			get_random_u32() % (MAX_DELAY_MS - MIN_DELAY_MS + 1);
		INIT_WORK(&job->work, run_job);

		if (!queue_work(lab_queue, &job->work)) {
			pr_err("could not queue job %u\n", job->id);
			/* Drain any submitted work before failing module load. */
			destroy_workqueue(lab_queue);
			return -EBUSY;
		}
	}

	pr_info("queued %u jobs; init returns without waiting\n", JOB_COUNT);
	return 0;
}

static void __exit tsulab4_exit(void)
{
	/* Only init submits work. Callbacks do not enqueue more jobs. */
	flush_workqueue(lab_queue);
	destroy_workqueue(lab_queue);
	pr_info("all %u jobs completed; queue destroyed\n", JOB_COUNT);
}

module_init(tsulab4_init);
module_exit(tsulab4_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Staged jobs on a private workqueue");
