// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/dmi.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/utsname.h>
#include <generated/utsrelease.h>
#include <asm/amd/node.h>
#include <asm/processor.h>

static int read_smn_word(u32 address, u32 *word)
{
#ifdef LHM_UMC_PINNACLE_RESEARCH
	int rc = amd_smn_read(0, address, word);

	pr_info("read node=0 umc=%u address=0x%06x transport_rc=%d raw=0x%08x\n",
		address >> 20, address, rc, *word);
	return rc;
#else
	return amd_smn_read(0, address, word);
#endif
}

#include "snapshot.h"

static bool stand_matches(void)
{
	if (boot_cpu_data.x86_vendor != X86_VENDOR_AMD ||
	    boot_cpu_has(X86_FEATURE_HYPERVISOR) || amd_num_nodes() != 1)
		return false;
#ifdef LHM_UMC_RENOIR
	return !strcmp(init_utsname()->release, UTS_RELEASE) &&
	       boot_cpu_data.x86 == 0x17 && boot_cpu_data.x86_model == 0x60 &&
	       !strcmp(boot_cpu_data.x86_model_id, "AMD Ryzen 7 4800H with Radeon Graphics") &&
	       dmi_match(DMI_BOARD_VENDOR, "ASUSTeK COMPUTER INC.") &&
	       dmi_match(DMI_BOARD_NAME, "G713IC") &&
	       dmi_match(DMI_BIOS_VERSION, "G713IC.329");
#elif defined(LHM_UMC_PINNACLE_RESEARCH)
	return (!strcmp(init_utsname()->release, "7.0.0-43-generic") ||
		!strcmp(init_utsname()->release, "7.0.0-44-generic")) &&
	       !strcmp(init_utsname()->release, UTS_RELEASE) &&
	       boot_cpu_data.x86 == 0x17 && boot_cpu_data.x86_model == 0x08 &&
	       boot_cpu_data.x86_stepping == 2 &&
	       !strcmp(boot_cpu_data.x86_model_id, "AMD Ryzen 7 2700X Eight-Core Processor") &&
	       dmi_match(DMI_BOARD_VENDOR, "ASUSTeK COMPUTER INC.") &&
	       dmi_match(DMI_BOARD_NAME, "ROG STRIX B350-F GAMING") &&
	       dmi_match(DMI_BIOS_VERSION, "6203");
#else
	return !strcmp(init_utsname()->release, "7.0.0-43-generic") &&
	       boot_cpu_data.x86 == 0x19 && boot_cpu_data.x86_model == 0x21 &&
	       boot_cpu_data.x86_stepping == 0 &&
	       !strcmp(boot_cpu_data.x86_model_id, "AMD Ryzen 9 5950X 16-Core Processor") &&
	       dmi_match(DMI_BOARD_VENDOR, "Gigabyte Technology Co., Ltd.") &&
	       dmi_match(DMI_BOARD_NAME, "B550 AORUS PRO V2") &&
	       dmi_match(DMI_BIOS_VERSION, "F18");
#endif
}

static int __init lhm_umc_word_init(void)
{
	struct snapshot result = {0};
	bool matches = stand_matches();
	unsigned int index;
	int rc;

#ifdef LHM_UMC_PINNACLE_RESEARCH
	pr_info("research format_revision=3 decoder=none bios=%s kernel=%s\n",
		dmi_get_system_info(DMI_BIOS_VERSION), init_utsname()->release);
#endif
	pr_info("begin node=0 profile_match=%u\n", matches);
	rc = collect_snapshot(matches, &result);
	for (index = 0; index < UMC_COUNT; ++index) {
		const struct channel_result *channel = &result.channels[index];
		u32 address = umc_bases[index] + TIMING_WORD;

		if (!channel->attempted) {
			pr_info("umc=%u address=0x%06x status=not_attempted\n", index, address);
		} else if (channel->transport_rc) {
			pr_info("umc=%u address=0x%06x status=read_error transport_rc=%d\n",
				index, address, channel->transport_rc);
		} else if (!channel->valid) {
			pr_info("umc=%u address=0x%06x status=invalid_word transport_rc=0 raw=0x%08x\n",
				index, address, channel->raw);
		} else if (!rc) {
			pr_info("umc=%u words=0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x\n",
				index, channel->raw, channel->extra[0], channel->extra[1],
				channel->extra[2], channel->extra[3], channel->extra[4], channel->extra[5],
				channel->extra[6], channel->extra[7], channel->extra[8]);
		}
	}
	pr_info("end rc=%d failure_address=0x%06x\n", rc, result.failed_address);
	return rc;
}

static void __exit lhm_umc_word_exit(void)
{
	pr_info("unloaded\n");
}

module_init(lhm_umc_word_init);
module_exit(lhm_umc_word_exit);
MODULE_LICENSE("GPL");
#ifdef LHM_UMC_RENOIR
MODULE_DESCRIPTION("One diagnostic DDR4 UMC timing snapshot on ASUS G713IC Renoir");
MODULE_VERSION("1");
#elif defined(LHM_UMC_PINNACLE_RESEARCH)
MODULE_DESCRIPTION("Read-only research DDR4 UMC capture on ASUS B350-F Pinnacle Ridge");
MODULE_VERSION("1");
#else
MODULE_DESCRIPTION("One fixed DDR4 UMC timing snapshot on a reviewed Vermeer stand");
#endif
