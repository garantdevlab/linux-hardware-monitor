// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/dmi.h>
#include <linux/init.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/utsname.h>
#include <asm/amd/node.h>
#include <asm/processor.h>
#include <generated/utsrelease.h>

#define PINNACLE_SVI_FLAGS 0x0005a008
#define PINNACLE_SVI_CPU 0x0005a00c
#define PINNACLE_SVI_SOC 0x0005a010

static bool endpoint_ready;

static bool platform_matches(void)
{
	return boot_cpu_data.x86_vendor == X86_VENDOR_AMD &&
	       !boot_cpu_has(X86_FEATURE_HYPERVISOR) &&
	       boot_cpu_data.x86 == 0x17 &&
	       boot_cpu_data.x86_model == 0x08 &&
	       boot_cpu_data.x86_stepping == 2 &&
	       !strcmp(boot_cpu_data.x86_model_id, "AMD Ryzen 7 2700X Eight-Core Processor") &&
	       dmi_match(DMI_BOARD_VENDOR, "ASUSTeK COMPUTER INC.") &&
	       dmi_match(DMI_BOARD_NAME, "ROG STRIX B350-F GAMING") &&
	       dmi_match(DMI_BIOS_VERSION, "6203") &&
	       (!strcmp(init_utsname()->release, "7.0.0-43-generic") ||
		!strcmp(init_utsname()->release, "7.0.0-44-generic")) &&
	       !strcmp(init_utsname()->release, UTS_RELEASE);
}

static int raw_get(char *buffer, const struct kernel_param *param)
{
	u32 flags = 0, cpu = 0, soc = 0;
	u64 start, end;
	int flags_status, cpu_status, soc_status;

	if (!READ_ONCE(endpoint_ready))
		return -ENODEV;
	start = ktime_get_raw_ns();
	flags_status = amd_smn_read(0, PINNACLE_SVI_FLAGS, &flags);
	cpu_status = amd_smn_read(0, PINNACLE_SVI_CPU, &cpu);
	soc_status = amd_smn_read(0, PINNACLE_SVI_SOC, &soc);
	end = ktime_get_raw_ns();

	return scnprintf(buffer, PAGE_SIZE, "LHM-SVI2-RAW-1 %llu %llu %d %08x %d %08x %d %08x\n",
			 (unsigned long long)start, (unsigned long long)end,
			 flags_status, flags, cpu_status, cpu, soc_status, soc);
}

static const struct kernel_param_ops raw_ops = {
	.get = raw_get,
};
module_param_cb(raw, &raw_ops, NULL, 0400);
MODULE_PARM_DESC(raw, "Read three fixed Pinnacle Ridge SVI2 words on AMD Node 0");

static int __init lhm_pinnacle_svi2_init(void)
{
	struct pci_dev *root;
	bool matched;

	if (!platform_matches()) {
		pr_info("profile_not_matched\n");
		return -ENODEV;
	}
	if (amd_num_nodes() != 1) {
		pr_info("single_amd_node_required\n");
		return -ENODEV;
	}
	root = pci_get_domain_bus_and_slot(0, 0, PCI_DEVFN(0, 0));
	if (!root) {
		pr_info("host_bridge_missing\n");
		return -ENODEV;
	}
	matched = root->vendor == PCI_VENDOR_ID_AMD && root->device == 0x1450 &&
		  root->class == (PCI_CLASS_BRIDGE_HOST << 8);
	pci_dev_put(root);
	if (!matched) {
		pr_info("host_bridge_not_matched\n");
		return -ENODEV;
	}
	WRITE_ONCE(endpoint_ready, true);
	pr_info("read-only SVI2 research endpoint ready\n");
	return 0;
}

static void __exit lhm_pinnacle_svi2_exit(void)
{
	WRITE_ONCE(endpoint_ready, false);
}

module_init(lhm_pinnacle_svi2_init);
module_exit(lhm_pinnacle_svi2_exit);
MODULE_LICENSE("GPL");
MODULE_VERSION("1");
MODULE_DESCRIPTION("Read-only SVI2 research probe for qualified Pinnacle Ridge hardware");
