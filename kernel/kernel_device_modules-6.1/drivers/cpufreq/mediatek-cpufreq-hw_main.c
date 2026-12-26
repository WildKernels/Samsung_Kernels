// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 */

#include <linux/bitfield.h>
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/init.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/kdebug.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/panic_notifier.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/sched/clock.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <linux/timer.h>

#include "mediatek-cpufreq-hw_fdvfs.h"
#include "mtk_sip_svc.h"

#define LUT_MAX_ENTRIES			32U
#define LUT_FREQ			GENMASK(11, 0)
#define LUT_ROW_SIZE			0x4
#define CPUFREQ_HW_STATUS		BIT(0)
#define SVS_HW_STATUS			BIT(1)
#define POLL_USEC			1000
#define TIMEOUT_USEC			300000
#define REG_FREQ_SCALING		0x4cc/* from csram_base */
#define REG_STOP_CPUDVFS_LOG		0x128 /* from csram_base */
#define REG_QOS_OFF			0x20
#define CHECK_VAL			0X55AA55AA
#define COREL_NUM			4

u32 *g_pf_ctrl_enable;
u32 *g_pf_ctrl_max_freq;
u32 *g_pf_ctrl_min_freq;
u32 *g_pf_ctrl_interval;

enum {
	REG_FREQ_LUT_TABLE,
	REG_FREQ_ENABLE,
	REG_FREQ_PERF_STATE,
	REG_FREQ_HW_STATE,
	REG_EM_POWER_TBL,
	REG_FREQ_LATENCY,

	REG_ARRAY_SIZE,
};

struct cpufreq_mtk {
	struct cpufreq_frequency_table *table;
	void __iomem *reg_bases[REG_ARRAY_SIZE];
	int nr_opp;
	unsigned int last_index;
	cpumask_t related_cpus;
	long sb_ch;
	u64 pf_ts[COREL_NUM], pf_off_total_time;
	bool pf_set[COREL_NUM], pf_get[COREL_NUM];
};

static const u16 cpufreq_mtk_offsets[REG_ARRAY_SIZE] = {
	[REG_FREQ_LUT_TABLE]	= 0x0,
	[REG_FREQ_ENABLE]	= 0x84,
	[REG_FREQ_PERF_STATE]	= 0x88,
	[REG_FREQ_HW_STATE]	= 0x8C,
	[REG_EM_POWER_TBL]	= 0x90,
	[REG_FREQ_LATENCY]	= 0x114,
};

static struct cpufreq_mtk *mtk_freq_domain_map[NR_CPUS];
static bool freq_scaling_disabled = true;
static bool fdvfs_enabled;
static void __iomem *qos_base;

static int look_up_cpu(struct device *cpu_dev)
{
	unsigned int cpu = 0;

	for_each_possible_cpu(cpu) {
		if (cpu_dev == get_cpu_device(cpu))
			return cpu;
	}

	return 0; /* fallback to cpu0 */
}

#define PROC_FOPS_RW(name)                                              \
static int name ## _proc_open(struct inode *inode, struct file *file)	\
{                                                                       \
	return single_open(file, name ## _proc_show, pde_data(inode));      \
}                                                                       \
static const struct proc_ops name ## _proc_fops = {                         \
	.proc_open           = name ## _proc_open,                              \
	.proc_read           = seq_read,                                        \
	.proc_lseek         = seq_lseek,                                        \
	.proc_release        = single_release,                                  \
	.proc_write          = name ## _proc_write,								\
}

#define PROC_ENTRY(name)        {__stringify(name), &name ## _proc_fops}
#define PROC_ENTRY_DATA(name)   \
{__stringify(name), &name ## _proc_fops, g_ ## name}
#define MT_PREFETCH_SMC_ACT_SET		(1<<0UL)
#define MT_PREFETCH_SMC_ACT_CLR		(1<<1UL)
#define MT_PREFETCH_SMC_ACT_GET		(1<<2UL)
#define MT_PREFETCH_SMC_MAGIC		(0xDA000000)
#define CPUECTLR_EL1_PREFETCH_MASK	(0x1U << 21)
#define MS_TO_NS		(1000000L)
#define PF_MIN_INTERVAL		(300)   // 1s
#define PF_MAX_INTERVAL		(100000) // 100s

struct pf_work_struct {
	struct work_struct work;
	int pf_type;
};
enum pf_work_type {
	PF_DISABLE,
	PF_ENABLE,
};

static DECLARE_COMPLETION(pf_work_done);
static DEFINE_MUTEX(pf_ctrl_proc_mutex);
static int pf_ctrl_enable, pf_ctrl_max_freq, pf_ctrl_min_freq;
static int pf_ctrl_interval, pf_counter;
static bool pf_dis, last_pf_dis;
static struct pf_work_struct pf_switch_work;
static struct delayed_work pf_top_work;

static int pf_ctrl_enable_proc_show(struct seq_file *m, void *v)
{
	struct cpufreq_mtk *c = mtk_freq_domain_map[0];
	int pf_ctrl_en = READ_ONCE(pf_ctrl_enable);
	int cpu;

	if (pf_ctrl_en == 0)
		seq_puts(m, "pf_ctrl is disabled[0]\n");
	else if (pf_ctrl_en == 1)
		seq_puts(m, "pf_ctrl is enabled[1]\n");
	else
		seq_printf(m, "pf_ctrl is Unknown mode [%d]\n", pf_ctrl_en);

	if (READ_ONCE(last_pf_dis))
		seq_printf(m, "pf is turned off, counter=%d\n", pf_counter);
	else
		seq_printf(m, "pf is turned on, counter=%d\n", pf_counter);

	seq_printf(m, "pf off total time (ns)=%llu\n", c->pf_off_total_time);

	for (cpu = 0; cpu < COREL_NUM; cpu++)
		seq_printf(m, "cpu=%d, set=%d, get=%d, ts=%llu\n",
			cpu, c->pf_set[cpu], c->pf_get[cpu], c->pf_ts[cpu]);

	return 0;
}

static int pf_ctrl_setting_check(void)
{
	if (pf_ctrl_max_freq == 0 || pf_ctrl_min_freq == 0
					|| pf_ctrl_min_freq > pf_ctrl_max_freq) {
		pr_info("Invalid min/max\n");
		return -EINVAL;
	}
	if (pf_ctrl_interval == 0) {
		pr_info("Invalid interval\n");
		return -EINVAL;
	}
	return 0;
}

static ssize_t pf_ctrl_enable_proc_write(struct file *file,
	const char __user *buffer, size_t count, loff_t *pos)
{
	unsigned int enable = 0;
	int rc;
	char *buf = (char *) __get_free_page(GFP_USER);

	if (!buf)
		return -ENOMEM;

	if (count > 255) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	if (copy_from_user(buf, buffer, count)) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	rc = kstrtoint(buf, 10, &enable);

	if (rc < 0)
		pr_info("Usage: echo (0:disable 1:enable)\n");
	else if (enable == READ_ONCE(pf_ctrl_enable))
		pr_info("Duplicated operation!\n");
	else if (enable == 0 || enable == 1) {

		if (enable && pf_ctrl_setting_check())
			return -EINVAL;

		mutex_lock(&pf_ctrl_proc_mutex);
		WRITE_ONCE(pf_ctrl_enable, enable);

		if (!READ_ONCE(pf_ctrl_enable)) {
			pr_notice_ratelimited("%s pf_ctrl_enable=false, turn on pf\n", __func__);
			cancel_delayed_work_sync(&pf_top_work);
		}
		schedule_delayed_work(&pf_top_work, 0);
		mutex_unlock(&pf_ctrl_proc_mutex);
	}

	free_page((unsigned long)buf);
	return count;
}
PROC_FOPS_RW(pf_ctrl_enable);


static int pf_ctrl_max_freq_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "pf_ctrl Max Freq: %d (kHz)\n", pf_ctrl_max_freq);
	return 0;
}

static int pf_ctrl_min_freq_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "pf_ctrl Min Freq: %d (kHz)\n", pf_ctrl_min_freq);
	return 0;
}

static int pf_ctrl_interval_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "pf_ctrl Interval: %d (ms)\n", pf_ctrl_interval);
	return 0;
}

static ssize_t pf_ctrl_max_freq_proc_write(struct file *file,
		const char __user *buffer, size_t count, loff_t *pos)
{
	unsigned int freq = 0;
	int rc;
	char *buf = (char *) __get_free_page(GFP_USER);

	if(READ_ONCE(pf_ctrl_enable)) {
		pr_info("Modifications can only be made if pf_ctrl_enable is disabled\n");
		return -EPERM;
	}

	if (!buf)
		return -ENOMEM;

	if (count > 255) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	if (copy_from_user(buf, buffer, count)) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	rc = kstrtoint(buf, 10, &freq);

	if (rc < 0)
		pr_info("Usage: echo max freq (kHz)\n");
	else
		pf_ctrl_max_freq = freq;

	free_page((unsigned long)buf);
	return count;
}
PROC_FOPS_RW(pf_ctrl_max_freq);

static ssize_t pf_ctrl_min_freq_proc_write(struct file *file,
		const char __user *buffer, size_t count, loff_t *pos)
{
	unsigned int freq = 0;
	int rc;
	char *buf = (char *) __get_free_page(GFP_USER);

	if(READ_ONCE(pf_ctrl_enable)) {
		pr_info("Modifications can only be made if pf_ctrl_enable is disabled\n");
		return -EPERM;
	}

	if (!buf)
		return -ENOMEM;

	if (count > 255) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	if (copy_from_user(buf, buffer, count)) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	rc = kstrtoint(buf, 10, &freq);

	if (rc < 0)
		pr_info("Usage: echo min freq (kHz)\n");
	else
		pf_ctrl_min_freq = freq;

	free_page((unsigned long)buf);
	return count;
}
PROC_FOPS_RW(pf_ctrl_min_freq);

static ssize_t pf_ctrl_interval_proc_write(struct file *file,
		const char __user *buffer, size_t count, loff_t *pos)
{
	unsigned int interval = 0;
	int rc;
	char *buf = (char *) __get_free_page(GFP_USER);

	if(READ_ONCE(pf_ctrl_enable)) {
		pr_info("Modifications can only be made if pf_ctrl_enable is disabled\n");
		return -EPERM;
	}

	if (!buf)
		return -ENOMEM;

	if (count > 255) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	if (copy_from_user(buf, buffer, count)) {
		free_page((unsigned long)buf);
		return -EINVAL;
	}

	rc = kstrtoint(buf, 10, &interval);

	if (rc < 0)
		pr_info("Usage: echo interval (ms)\n");
	else if (interval < PF_MIN_INTERVAL)
		pr_info("Usage: min interval is %d (ms)\n", PF_MIN_INTERVAL);
	else if (interval > PF_MAX_INTERVAL)
		pr_info("Usage: max interval is %d (ms)\n", PF_MAX_INTERVAL);
	else
		pf_ctrl_interval = interval;

	free_page((unsigned long)buf);
	return count;
}
PROC_FOPS_RW(pf_ctrl_interval);

static int create_pf_ctrl_fs(void)
{
	struct proc_dir_entry *dir = NULL;
	int i;

	struct pentry {
		const char *name;
		const struct proc_ops *fops;
		void *data;
	};

	const struct pentry entries[] = {
		PROC_ENTRY_DATA(pf_ctrl_enable),
		PROC_ENTRY_DATA(pf_ctrl_max_freq),
		PROC_ENTRY_DATA(pf_ctrl_min_freq),
		PROC_ENTRY_DATA(pf_ctrl_interval),
	};

	/* create /proc/pf_ctrl */
	dir = proc_mkdir("pf_ctrl", NULL);
	if (!dir) {
		pr_info("fail to create /proc/pf_ctrl @ %s()\n",
								__func__);
		return -ENOMEM;
	}

	for (i = 0; i < ARRAY_SIZE(entries); i++) {
		if (!proc_create_data
			(entries[i].name, 0664,
			dir, entries[i].fops, NULL))
			pr_info("%s(), create /proc/pf_ctrl/%s failed\n",
						__func__, entries[i].name);
	}

	return 0;
}

static void pf_switch_work_function(struct work_struct *work)
{
	struct arm_smccc_res res;
	struct cpufreq_mtk *c = mtk_freq_domain_map[0];
	unsigned int cpu = smp_processor_id();
	struct pf_work_struct *pf_work = container_of(work, struct pf_work_struct, work);
	unsigned int smc_act = pf_work->pf_type == PF_DISABLE ?
			MT_PREFETCH_SMC_ACT_SET : MT_PREFETCH_SMC_ACT_CLR;
	u64 off_ts = c->pf_ts[cpu];

	c->pf_ts[cpu] = sched_clock();
	if (cpu == 0 && off_ts != 0)
		c->pf_off_total_time += c->pf_ts[cpu] - off_ts;

	c->pf_set[cpu] = pf_work->pf_type == PF_DISABLE ? 1 : 0;
	arm_smccc_smc(MTK_SIP_CACHE_CONTROL,
			smc_act | MT_PREFETCH_SMC_MAGIC,
			0, 0, 0, 0, 0, 0, &res);

	arm_smccc_smc(MTK_SIP_CACHE_CONTROL,
			MT_PREFETCH_SMC_ACT_GET | MT_PREFETCH_SMC_MAGIC,
			0, 0, 0, 0, 0, 0, &res);
	c->pf_get[cpu] = (bool)(res.a0 & CPUECTLR_EL1_PREFETCH_MASK);

	complete(&pf_work_done);
}

static void trigger_pf_work(int type)
{
	int cpu;

	cpus_read_lock();
	for_each_online_cpu(cpu) {
		if (cpu >= COREL_NUM)
			continue;
		if (type == PF_DISABLE || type == PF_ENABLE){
			pf_switch_work.pf_type = type;
			reinit_completion(&pf_work_done);
			schedule_work_on(cpu, &pf_switch_work.work);
			wait_for_completion(&pf_work_done);
		}
	}
	cpus_read_unlock();
}

static void pf_main_work(struct work_struct *work)
{
	bool pf_dis_flag = READ_ONCE(pf_dis);

	// disable by procfs
	if (!READ_ONCE(pf_ctrl_enable) && READ_ONCE(last_pf_dis)) {
		trigger_pf_work(PF_ENABLE);
		WRITE_ONCE(last_pf_dis, false);
		pf_counter++;
		return;
	}

	if (READ_ONCE(last_pf_dis) != pf_dis_flag) {
		if (pf_dis_flag)
			trigger_pf_work(PF_DISABLE);
		else
			trigger_pf_work(PF_ENABLE);

		WRITE_ONCE(last_pf_dis, pf_dis_flag);
		pf_counter++;
	}

	if (READ_ONCE(pf_ctrl_enable))
		schedule_delayed_work(&pf_top_work, msecs_to_jiffies(pf_ctrl_interval));
}

static int __maybe_unused
mtk_cpufreq_get_cpu_power(struct device *cpu_dev, unsigned long *uW,
		unsigned long *KHz)
{
	int cpu = look_up_cpu(cpu_dev);
	struct cpufreq_mtk *c = mtk_freq_domain_map[cpu];
	int i;

	for (i = 0; i < c->nr_opp; i++) {
		if (c->table[i].frequency < *KHz)
			break;
	}
	i--;

	*KHz = c->table[i].frequency;
	*uW = readl_relaxed(c->reg_bases[REG_EM_POWER_TBL] +
			    i * LUT_ROW_SIZE) / 1000;

	return 0;
}

int stop_dvfs_log(struct notifier_block *self, unsigned long cmd, void *ptr)
{
	static atomic_t first_exception = ATOMIC_INIT(0);
	struct cpufreq_mtk *c = mtk_freq_domain_map[0];
	void __iomem *csram_base_add_0x10;
	void __iomem *stop_dvfs_log;

	if(c) {
		if(atomic_cmpxchg(&first_exception, 0, 1) != 0)
			return NOTIFY_DONE;
		csram_base_add_0x10 = c->reg_bases[REG_FREQ_LUT_TABLE];
		stop_dvfs_log = csram_base_add_0x10 + REG_STOP_CPUDVFS_LOG - 0x10;
		writel_relaxed(0x1, stop_dvfs_log);
		pr_info("cpufreq stop DVFS log done\n");
	}
	return NOTIFY_DONE;
}
EXPORT_SYMBOL_GPL(stop_dvfs_log);

static struct notifier_block die_blk = {
	.notifier_call = stop_dvfs_log,
	.priority = INT_MAX,
};

static struct notifier_block panic_blk = {
	.notifier_call = stop_dvfs_log,
	.priority = INT_MAX,
};
static int mtk_cpufreq_hw_target_index(struct cpufreq_policy *policy,
				       unsigned int index)
{
	struct cpufreq_mtk *c = policy->driver_data;

	if (!freq_scaling_disabled) {
		int target_freq = policy->freq_table[index].frequency;

		if (fdvfs_enabled)
			cpufreq_fdvfs_switch(target_freq, policy);
		else
			writel_relaxed(target_freq, c->reg_bases[REG_FREQ_PERF_STATE]);
	} else
		writel_relaxed(index, c->reg_bases[REG_FREQ_PERF_STATE]);

	return 0;
}

static unsigned int mtk_cpufreq_hw_get(unsigned int cpu)
{
	struct cpufreq_mtk *c;
	unsigned int index, nr_opp;

	c = mtk_freq_domain_map[cpu];
	nr_opp = c->nr_opp;

	index = readl_relaxed(c->reg_bases[REG_FREQ_PERF_STATE]);

	if (index <= LUT_MAX_ENTRIES - 1) {
		index = min(index, LUT_MAX_ENTRIES - 1);
		return c->table[index].frequency;
	} else if (c->table[0].frequency >= index && index >= c->table[nr_opp - 1].frequency) {
		return index;
	}

	return UINT_MAX;
}

static unsigned int mtk_cpufreq_hw_fast_switch(struct cpufreq_policy *policy,
					       unsigned int target_freq)
{
	struct cpufreq_mtk *c = policy->driver_data;
	unsigned int index;
#if IS_ENABLED(CONFIG_MTK_IRQ_MONITOR_DEBUG)
	u64 ts[2];

	ts[0] = sched_clock();
#endif

	if (policy->cached_target_freq == target_freq)
		index = policy->cached_resolved_idx;
	else
		index = cpufreq_table_find_index_dl(policy, target_freq, false);

	if (fdvfs_enabled) {
		if(c->sb_ch && c->sb_ch != -1)
			cpufreq_fdvfs_cci_switch(c->sb_ch);
		cpufreq_fdvfs_switch(target_freq, policy);
	}
	else {
		if(qos_base && c->sb_ch) {
			c->sb_ch == -1 ?
			writel_relaxed(0, qos_base + REG_QOS_OFF):
			writel_relaxed(c->sb_ch, qos_base + REG_QOS_OFF);
		}
		if (!freq_scaling_disabled) // Frequency scaling enabled
			writel_relaxed(target_freq, c->reg_bases[REG_FREQ_PERF_STATE]);
		else
			writel_relaxed(index, c->reg_bases[REG_FREQ_PERF_STATE]);
	}

	if (cpumask_test_cpu(0, policy->related_cpus)) {
		if (target_freq < pf_ctrl_min_freq && !READ_ONCE(pf_dis))
			WRITE_ONCE(pf_dis, true);
		else if (target_freq > pf_ctrl_max_freq && READ_ONCE(pf_dis))
			WRITE_ONCE(pf_dis, false);
	}

	if (c->last_index == index)
		return 0;
	c->last_index = index;

#if IS_ENABLED(CONFIG_MTK_IRQ_MONITOR_DEBUG)
	ts[1] = sched_clock();

	if ((ts[1] - ts[0] > 100000ULL) && in_hardirq()) {
		printk_deferred("%s duration %llu, ts[0]=%llu, ts[1]=%llu\n",
			__func__, ts[1] - ts[0], ts[0], ts[1]);
	}
#endif

	return policy->freq_table[index].frequency;
}

static int mtk_cpufreq_hw_cpu_init(struct cpufreq_policy *policy)
{
	struct cpufreq_mtk *c;
	struct pm_qos_request *qos_request;
	int sig, pwr_hw = CPUFREQ_HW_STATUS | SVS_HW_STATUS;
	unsigned int latency;

	qos_request = kzalloc(sizeof(*qos_request), GFP_KERNEL);
	if (!qos_request)
		return -ENOMEM;

	c = mtk_freq_domain_map[policy->cpu];
	if (!c) {
		pr_info("No scaling support for CPU%d\n", policy->cpu);
		kfree(qos_request);
		return -ENODEV;
	}

	cpumask_copy(policy->cpus, &c->related_cpus);

	policy->freq_table = c->table;
	policy->driver_data = c;

	latency = readl_relaxed(c->reg_bases[REG_FREQ_LATENCY]);
	if (!latency)
		latency = CPUFREQ_ETERNAL;

	/* us convert to ns */
	policy->cpuinfo.transition_latency = latency * 1000;

	policy->fast_switch_possible = true;

	/* Let CPUs leave idle-off state for SVS CPU initializing */
	cpu_latency_qos_add_request(qos_request, PM_QOS_DEFAULT_VALUE);

	/* HW should be in enabled state to proceed now */
	writel_relaxed(0x1, c->reg_bases[REG_FREQ_ENABLE]);

	if (readl_poll_timeout(c->reg_bases[REG_FREQ_HW_STATE], sig,
			       (sig & pwr_hw) == pwr_hw, POLL_USEC,
			       TIMEOUT_USEC)) {
		if (!(sig & CPUFREQ_HW_STATUS)) {
			pr_info("cpufreq hardware of CPU%d is not enabled\n",
				policy->cpu);
			cpu_latency_qos_remove_request(qos_request);
			kfree(qos_request);
			return -ENODEV;
		}

		pr_info("SVS of CPU%d is not enabled\n", policy->cpu);
	}

	cpu_latency_qos_remove_request(qos_request);
	kfree(qos_request);

	return 0;
}

static int mtk_cpufreq_hw_cpu_exit(struct cpufreq_policy *policy)
{
	struct cpufreq_mtk *c;

	c = mtk_freq_domain_map[policy->cpu];
	if (!c) {
		pr_info("No scaling support for CPU%d\n", policy->cpu);
		return -ENODEV;
	}

	/* HW should be in paused state now */
	writel_relaxed(0x0, c->reg_bases[REG_FREQ_ENABLE]);

	return 0;
}

static void mtk_cpufreq_register_em(struct cpufreq_policy *policy)
{
	struct em_data_callback em_cb = EM_DATA_CB(mtk_cpufreq_get_cpu_power);
	struct cpufreq_mtk *c = policy->driver_data;

	if (!c->nr_opp) {
		pr_info("%s: %d: CPU%d: Get opp failed\n", __func__, __LINE__,
				policy->cpu);
		return;
	}

	em_dev_register_perf_domain(get_cpu_device(policy->cpu), c->nr_opp, &em_cb, policy->cpus,
			true);
}

static struct cpufreq_driver cpufreq_mtk_hw_driver = {
	.flags		= CPUFREQ_NEED_INITIAL_FREQ_CHECK |
			  CPUFREQ_HAVE_GOVERNOR_PER_POLICY |
			  CPUFREQ_IS_COOLING_DEV,
	.verify		= cpufreq_generic_frequency_table_verify,
	.target_index	= mtk_cpufreq_hw_target_index,
	.get		= mtk_cpufreq_hw_get,
	.init		= mtk_cpufreq_hw_cpu_init,
	.exit		= mtk_cpufreq_hw_cpu_exit,
	.register_em	= mtk_cpufreq_register_em,
	.fast_switch	= mtk_cpufreq_hw_fast_switch,
	.name		= "mtk-cpufreq-hw",
	.attr		= cpufreq_generic_attr,
};

static int mtk_cpu_create_freq_table(struct platform_device *pdev,
				     struct cpufreq_mtk *c)
{
	struct device *dev = &pdev->dev;
	void __iomem *base_table;
	u32 data, i, freq, prev_freq = 0;

	c->table = devm_kcalloc(dev, LUT_MAX_ENTRIES + 1,
				sizeof(*c->table), GFP_KERNEL);
	if (!c->table)
		return -ENOMEM;

	base_table = c->reg_bases[REG_FREQ_LUT_TABLE];

	for (i = 0; i < LUT_MAX_ENTRIES; i++) {
		data = readl_relaxed(base_table + (i * LUT_ROW_SIZE));
		freq = FIELD_GET(LUT_FREQ, data) * 1000;

		if (freq == prev_freq)
			break;

		c->table[i].frequency = freq;

		dev_dbg(dev, "index=%d freq=%d\n",
			i, c->table[i].frequency);

		prev_freq = freq;
	}

	c->table[i].frequency = CPUFREQ_TABLE_END;
	c->nr_opp = i;

	return 0;
}

static int mtk_get_related_cpus(int index, struct cpufreq_mtk *c)
{
	struct device_node *cpu_np;
	struct of_phandle_args args;
	int cpu, ret;

	for_each_possible_cpu(cpu) {
		cpu_np = of_cpu_device_node_get(cpu);
		if (!cpu_np)
			continue;

		ret = of_parse_phandle_with_args(cpu_np, "performance-domains",
						 "#performance-domain-cells", 0,
						 &args);
		of_node_put(cpu_np);
		if (ret < 0)
			continue;

		if (index == args.args[0]) {
			cpumask_set_cpu(cpu, &c->related_cpus);
			mtk_freq_domain_map[cpu] = c;
		}
	}

	return 0;
}

static int mtk_cpu_resources_init(struct platform_device *pdev,
				  unsigned int cpu, int index,
				  const u16 *offsets)
{
	struct cpufreq_mtk *c;
	struct device *dev = &pdev->dev;
	int ret, i;
	void __iomem *base;

	if (mtk_freq_domain_map[cpu])
		return 0;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	base = devm_platform_ioremap_resource(pdev, index);
	if (IS_ERR(base))
		return PTR_ERR(base);

	for (i = REG_FREQ_LUT_TABLE; i < REG_ARRAY_SIZE; i++)
		c->reg_bases[i] = base + offsets[i];

	ret = mtk_get_related_cpus(index, c);
	if (ret) {
		dev_info(dev, "Domain-%d failed to get related CPUs\n", index);
		return ret;
	}

	ret = mtk_cpu_create_freq_table(pdev, c);
	if (ret) {
		dev_info(dev, "Domain-%d failed to create freq table\n", index);
		return ret;
	}

	return 0;
}

static int mtk_cpufreq_hw_driver_probe(struct platform_device *pdev)
{
	struct device_node *cpu_np;
	struct device_node *hvfs_node, *csram_sys_node, *qos_node;
	struct of_phandle_args args;
	struct resource *csram_res;
	struct resource *qos_res;
	struct platform_device *pdev_c;
	struct platform_device *pdev_qos;
	static void __iomem *csram_base;
	const u16 *offsets;
	unsigned int cpu;
	int ret;

	offsets = of_device_get_match_data(&pdev->dev);
	if (!offsets)
		return -EINVAL;

	hvfs_node = of_find_node_by_name(NULL, "cpuhvfs");
	if (hvfs_node == NULL) {
		pr_notice("failed to find node @ %s\n", __func__);
		return -ENODEV;
	}

	pdev_c = of_find_device_by_node(hvfs_node);
	if (pdev_c == NULL) {
		pr_notice("failed to find pdev @ %s\n", __func__);
		return -EINVAL;
	}

	csram_res = platform_get_resource(pdev_c, IORESOURCE_MEM, 1);
	if (!csram_res) {
		pr_notice("failed to get mem resource @ %s\n", __func__);
		return -ENODEV;
	}

	if (!request_mem_region(csram_res->start, resource_size(csram_res),
			csram_res->name)) {
		pr_notice("failed to request resource %pR\n", csram_res);
		return -EBUSY;
	}

	csram_base = ioremap(csram_res->start, resource_size(csram_res));
	if (!csram_base) {
		pr_notice("failed to map csram_base @ %s\n", __func__);
		ret = -ENOMEM;
		goto release_region;
	}

	csram_sys_node = of_parse_phandle(hvfs_node, "csram-sys-base", 0);
	if (csram_sys_node != NULL) {
		static void __iomem *csram_sys_base;

		csram_sys_base = of_iomap(csram_sys_node, 0);
		if (readl_relaxed(csram_sys_base) != CHECK_VAL ||
		    !readl_relaxed(csram_sys_base + 0x10 + cpufreq_mtk_offsets[3])) {
			pr_notice("%s: cpufreq hardware not enable\n", __func__);
			ret = -ENOMEM;
			iounmap(csram_base);
			goto release_region;
		}
		pr_notice("%s: cpufreq hardware enable\n", __func__);
	}

	if (readl_relaxed(csram_base + REG_FREQ_SCALING)){
		freq_scaling_disabled = false;
		iounmap(csram_base);
		release_mem_region(csram_res->start, resource_size(csram_res));
	}
	fdvfs_enabled = check_fdvfs_support() == 1 ? true : false;

	qos_node = of_find_node_by_name(NULL, "cpuqos-v3");
	if (!qos_node) {
		pr_info("without cpuqos-v3 @ %s\n", __func__);
		qos_base = NULL;
	} else {
		pdev_qos = of_find_device_by_node(qos_node);
		if (!pdev_qos) {
			pr_info("without cpuqos_v3 pdev @ %s\n", __func__);
			qos_base = NULL;
		} else {
			qos_res = platform_get_resource(pdev_qos,
							IORESOURCE_MEM, 0);
			if (qos_res) {
				qos_base = ioremap(qos_res->start,
						resource_size(qos_res));
			} else {
				pr_info("%s no qos resource\n", __func__);
				qos_base = NULL;
			}
		}
	}

	for_each_possible_cpu(cpu) {
		cpu_np = of_cpu_device_node_get(cpu);
		if (!cpu_np) {
			dev_info(&pdev->dev, "Failed to get cpu %d device\n",
				cpu);
			return -ENODEV;
		}

		ret = of_parse_phandle_with_args(cpu_np, "performance-domains",
						 "#performance-domain-cells", 0,
						 &args);
		if (ret < 0)
			return ret;

		/* Get the bases of cpufreq for domains */
		ret = mtk_cpu_resources_init(pdev, cpu, args.args[0], offsets);
		if (ret) {
			dev_info(&pdev->dev, "CPUFreq resource init failed\n");
			return ret;
		}
	}

	INIT_DELAYED_WORK(&pf_top_work, pf_main_work);
	pf_switch_work.pf_type = PF_ENABLE;
	INIT_WORK(&pf_switch_work.work, pf_switch_work_function);

	create_pf_ctrl_fs();

	ret = cpufreq_register_driver(&cpufreq_mtk_hw_driver);
	if (ret) {
		dev_info(&pdev->dev, "CPUFreq HW driver failed to register\n");
		return ret;
	}
	register_die_notifier(&die_blk);
	atomic_notifier_chain_register(&panic_notifier_list, &panic_blk);

	return 0;

release_region:
	release_mem_region(csram_res->start, resource_size(csram_res));
	return ret;
}

static int mtk_cpufreq_hw_driver_remove(struct platform_device *pdev)
{
	return cpufreq_unregister_driver(&cpufreq_mtk_hw_driver);
}

static const struct of_device_id mtk_cpufreq_hw_match[] = {
	{ .compatible = "mediatek,cpufreq-hw", .data = &cpufreq_mtk_offsets },
	{}
};

static struct platform_driver mtk_cpufreq_hw_driver = {
	.probe = mtk_cpufreq_hw_driver_probe,
	.remove = mtk_cpufreq_hw_driver_remove,
	.driver = {
		.name = "mtk-cpufreq-hw",
		.of_match_table = mtk_cpufreq_hw_match,
	},
};
module_platform_driver(mtk_cpufreq_hw_driver);

MODULE_DESCRIPTION("Mediatek cpufreq-hw driver");
MODULE_LICENSE("GPL");
