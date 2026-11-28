// SPDX-License-Identifier: GPL-2.0
#include <linux/dmi.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/utsname.h>
#include <asm/amd/node.h>
#include <asm/processor.h>

static int effective_vid_get(char *buffer, const struct kernel_param *parameter)
{
	u32 word = 0;
	int status = amd_smn_read(0, 0x5a050, &word);

	return status ? status : scnprintf(buffer, PAGE_SIZE, "%08x\n", word);
}

static const struct kernel_param_ops effective_vid_ops = {
	.get = effective_vid_get,
};
module_param_cb(effective_vid, &effective_vid_ops, NULL, 0400);

static int __init lhm_cpu_vid_init(void)
{
	if (boot_cpu_data.x86_vendor != X86_VENDOR_AMD ||
	    boot_cpu_data.x86 != 0x19 || boot_cpu_data.x86_model != 0x21 ||
	    boot_cpu_data.x86_stepping != 0 ||
	    boot_cpu_has(X86_FEATURE_HYPERVISOR) || amd_num_nodes() != 1 ||
	    !dmi_match(DMI_BOARD_VENDOR, "Gigabyte Technology Co., Ltd.") ||
	    !dmi_match(DMI_BOARD_NAME, "B550 AORUS PRO V2") ||
	    !dmi_match(DMI_BIOS_VERSION, "F18") ||
	    strcmp(init_utsname()->release, "7.0.0-43-generic"))
		return -ENODEV;
	return 0;
}

static void __exit lhm_cpu_vid_exit(void)
{
}

module_init(lhm_cpu_vid_init);
module_exit(lhm_cpu_vid_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Read-only Effective VID for the qualified Vermeer stand");
