// SPDX-License-Identifier: GPL-2.0
// Lets a program forget what this processor has learned about branches, for the processor that it runs on.
//
// Linux does this when it switches from one process to another, but not between threads of one process. A tenant VM host
// runs many tenants in one process, so it asks for it here, before a thread goes from one tenant to another.
//
// The caller has to stay on its processor from the flush until it is done with the tenant, so it pins its thread.
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include "atto_predictor_flush.h"

#if defined(CONFIG_X86)
#include <asm/cpufeature.h>
#include <asm/msr.h>
static bool available(void)
{
	return boot_cpu_has(X86_FEATURE_IBPB);
}
static int flush(void)
{
	// Indirect Branch Predictor Barrier. The safe form reports a processor or hypervisor that refuses it.
	return wrmsr_safe(MSR_IA32_PRED_CMD, PRED_CMD_IBPB, 0) ? -EIO : 0;
}
#elif defined(CONFIG_ARM64)
#include <asm/barrier.h>
#include <asm/sysreg.h>
static bool available(void)
{
	// FEAT_SPECRES: 1 or more means CFP RCTX, DVP RCTX and CPP RCTX exist.
	return ((read_sysreg_s(SYS_ID_AA64ISAR1_EL1) >> 40) & 0xf) != 0;
}
static int flush(void)
{
	// What programs (EL0, bits 25-24 = 0) did before must not steer what runs after this. Bit 16 means all address
	// spaces, so it does not matter which number this process has. Bit 26 is the non-secure world.
	const u64 context = BIT(26) | BIT(16);

	asm volatile("dsb ish\n\t"
		     "sys #3, c7, c3, #4, %0\n\t" // CFP RCTX
		     "dsb ish\n\tisb" : : "r" (context));
	return 0;
}
#else
static bool available(void) { return false; }
static int flush(void) { return -EOPNOTSUPP; }
#endif

static long atto_flush_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
	int result;

	if (command != ATTO_PREDICTOR_FLUSH || argument)
		return -ENOTTY;
	preempt_disable();
	result = flush();
	preempt_enable();
	return result;
}

static const struct file_operations atto_flush_operations = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = atto_flush_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};
static struct miscdevice atto_flush_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "atto_predictor_flush",
	.fops = &atto_flush_operations,
	.mode = 0600,
};

static int __init atto_flush_start(void)
{
	if (!available())
		return -ENODEV;
	return misc_register(&atto_flush_device);
}
static void __exit atto_flush_stop(void)
{
	misc_deregister(&atto_flush_device);
}
module_init(atto_flush_start);
module_exit(atto_flush_stop);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Branch predictor flush between the tenants of one process");
