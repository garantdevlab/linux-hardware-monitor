/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2020 Leonardo Gates <leogatesx9r@protonmail.com> */
/* Ryzen SMU Root Complex Communication */

#include <linux/module.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/hex.h>
#include <linux/ktime.h>
#include <linux/ioport.h>
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/time.h>
#include <linux/pci.h>
#include <asm/io.h>
#include <asm/e820/api.h>
#include <asm/msr.h>
#include <asm/pgtable.h>

#include "smu.h"

static bool lhm_pm_trace;
module_param(lhm_pm_trace, bool, 0400);
MODULE_PARM_DESC(lhm_pm_trace, "Trace the existing Pinnacle Ridge PM Table route");
static bool lhm_pm_live;
module_param(lhm_pm_live, bool, 0400);
MODULE_PARM_DESC(lhm_pm_live, "Expose only the qualified Pinnacle Ridge PM Table reader");
MODULE_INFO(lhm_pm_trace_format, "5");

enum { LHM_PINNACLE_PM_ID = 0x002b0000, LHM_PINNACLE_PM_BYTES = 0x28c };

static struct {
    enum smu_processor_codename    codename;

    // Optional RSMU mailbox addresses.
    u32                            addr_rsmu_mb_cmd;
    u32                            addr_rsmu_mb_rsp;
    u32                            addr_rsmu_mb_args;

    // Mandatory MP1 mailbox addresses.
    enum smu_if_version            mp1_if_ver;
    u32                            addr_mp1_mb_cmd;
    u32                            addr_mp1_mb_rsp;
    u32                            addr_mp1_mb_args;

    u32                            addr_hsmp_mb_cmd;
    u32                            addr_hsmp_mb_rsp;
    u32                            addr_hsmp_mb_args;

    // Optional PM table information.
    u64                            pm_dram_base;
    u32                            pm_dram_base_alt;
    u32                            pm_dram_map_size;
    u32                            pm_dram_map_size_alt;

    // Internal tracker to determine the minimum interval required to
    //  refresh the metrics table.
    u32                            pm_jiffies;
    bool                           pm_compared;
    bool                           pm_protocol_attempted;
    u32                            mp1_firmware_version;

    // Virtual addresses mapped to physical DRAM bases for PM table.
    u8 __iomem*                    pm_table_virt_addr;
    u8 __iomem*                    pm_table_virt_addr_alt;
} g_smu = {
    .codename                    = CODENAME_UNDEFINED,

    .addr_rsmu_mb_cmd            = 0,
    .addr_rsmu_mb_rsp            = 0,
    .addr_rsmu_mb_args           = 0,

    .mp1_if_ver                  = IF_VERSION_COUNT,
    .addr_mp1_mb_cmd             = 0,
    .addr_mp1_mb_rsp             = 0,
    .addr_mp1_mb_args            = 0,

    .addr_hsmp_mb_cmd = 0,
    .addr_hsmp_mb_rsp = 0,
    .addr_hsmp_mb_args = 0,

    .pm_dram_base                = 0,
    .pm_dram_base_alt            = 0,
    .pm_dram_map_size            = 0,
    .pm_dram_map_size_alt        = 0,
    .pm_jiffies                  = 0,

    .pm_table_virt_addr          = NULL,
    .pm_table_virt_addr_alt      = NULL,
};

// Both mutexes are defined separately because the SMN address space can be used
//  independently from the SMU but the SMU requires access to the SMN to execute commands.
static DEFINE_MUTEX(amd_pci_mutex);
static DEFINE_MUTEX(amd_smu_mutex);
static DEFINE_MUTEX(lhm_pm_read_mutex);

static bool trace_pinnacle_pm(void)
{
    return lhm_pm_trace && g_smu.codename == CODENAME_PINNACLERIDGE;
}

struct pm_page_range {
    u64 start;
    u64 end;
};

static int covers_pm_page(struct resource *resource, void *arg)
{
    const struct pm_page_range *range = arg;

    return resource->start <= range->start && resource->end >= range->end;
}

static bool pm_page_overlaps_pci_bar(const struct pm_page_range *range)
{
    struct pci_dev *dev = NULL;
    int bar;

    while ((dev = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, dev))) {
        for (bar = 0; bar <= PCI_ROM_RESOURCE; ++bar) {
            if ((pci_resource_flags(dev, bar) & IORESOURCE_MEM) &&
                pci_resource_len(dev, bar) &&
                pci_resource_start(dev, bar) <= range->end &&
                pci_resource_end(dev, bar) >= range->start) {
                pci_dev_put(dev);
                return true;
            }
        }
    }
    return false;
}

static const char *trace_pm_range(u64 base, unsigned int bytes)
{
    struct pm_page_range range = {base & PAGE_MASK, (base & PAGE_MASK) + PAGE_SIZE - 1};
    const u64 end = base + bytes - 1;
    const bool in_page = end <= range.end;
    const bool e820_ram = e820__mapped_any(range.start, range.end + 1, E820_TYPE_RAM);
    const bool e820_reserved = e820__mapped_any(range.start, range.end + 1, E820_TYPE_RESERVED);
    const bool e820_nvs = e820__mapped_any(range.start, range.end + 1, E820_TYPE_NVS);
    const bool e820_acpi = e820__mapped_any(range.start, range.end + 1, E820_TYPE_ACPI);
    const int ram = region_intersects(range.start, PAGE_SIZE, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE);
    const bool reserved = walk_iomem_res_desc(IORES_DESC_RESERVED, IORESOURCE_MEM, range.start,
                                              range.end, &range, covers_pm_page) > 0;
    const bool nvs = walk_iomem_res_desc(IORES_DESC_ACPI_NV_STORAGE, IORESOURCE_MEM, range.start,
                                         range.end, &range, covers_pm_page) > 0;
    const bool pci_bar = pm_page_overlaps_pci_bar(&range);
    const char *reason = !in_page ? "spans_pages" :
        (e820_ram || ram != REGION_DISJOINT) ? "overlaps_system_ram" :
        pci_bar ? "overlaps_pci_bar" :
        e820_acpi ? "overlaps_acpi_tables" :
        !((reserved && e820_reserved) || (nvs && e820_nvs)) ? "firmware_page_not_confirmed" : NULL;

    pr_info("lhm_pm_trace buffer_range base=0x%llx end=0x%llx bytes=%u page_start=0x%llx page_end=0x%llx e820_ram=%u e820_reserved=%u e820_nvs=%u e820_acpi=%u iomem_ram=%u reserved_page=%u nvs_page=%u pci_bar=%u uc_allowed=%u\n",
            base, end, bytes, range.start, range.end, e820_ram, e820_reserved, e820_nvs,
            e820_acpi, ram != REGION_DISJOINT, reserved, nvs, pci_bar, !reason);
    return reason;
}

static int trace_pm_pte(const u8 __iomem *region, u64 base, const char *method)
{
    unsigned int level = 0, slot = 0;
    const pte_t *entry = region ? lookup_address((unsigned long)region, &level) : NULL;
    int type = -1;
    bool pfn_match = false;
    u64 pat;

    if (entry && level == PG_LEVEL_4K) {
        const pte_t pte = READ_ONCE(*entry);
        const pteval_t bits = pte_val(pte);

        pfn_match = pte_present(pte) && pte_pfn(pte) == (base >> PAGE_SHIFT);
        slot = ((bits & _PAGE_PAT) ? 4 : 0) | ((bits & _PAGE_PCD) ? 2 : 0) |
            ((bits & _PAGE_PWT) ? 1 : 0);
        if (pfn_match && boot_cpu_has(X86_FEATURE_PAT) && !rdmsrq_safe(MSR_IA32_CR_PAT, &pat))
            type = (pat >> (8 * slot)) & 0xff;
    }
    pr_info("lhm_pm_trace mapping_pte method=%s present=%u pfn_match=%u level=%u pat_slot=%u pat_type=%d\n",
            method, entry != NULL, pfn_match, level, slot, type);
    return type;
}

static int pm_nonzero_bytes(const u8 __iomem *region, unsigned char *data, unsigned int bytes)
{
    int count = 0;
    unsigned int i;

    if (!region)
        return -1;
    memcpy_fromio(data, region, bytes);
    for (i = 0; i < bytes; ++i)
        count += data[i] != 0;
    return count;
}

struct pm_mapping_samples {
    int uc;
    int wb_after;
};

static struct pm_mapping_samples trace_pm_mapping(unsigned char *scratch, unsigned int bytes,
                                                  const char *label, unsigned char *frame)
{
    const u64 base = g_smu.pm_dram_base;
    const char *refusal = trace_pm_range(base, bytes);
    u8 __iomem *uncached;
    int wb_pat, uc_pat, wb_after_pat, uc, wb_after;

    if (refusal) {
        pr_info("lhm_pm_trace %s status=skipped reason=%s\n", label, refusal);
        return (struct pm_mapping_samples){-1, -1};
    }

    /* The caller serializes reads. Release the WB mapping before asking
     * the kernel for UC. Compare the same buffer without another SMU transfer.
     */
    wb_pat = trace_pm_pte(g_smu.pm_table_virt_addr, base, "ioremap_cache_before");
    iounmap(g_smu.pm_table_virt_addr);
    g_smu.pm_table_virt_addr = NULL;
    uncached = ioremap_uc(base, bytes);
    uc_pat = trace_pm_pte(uncached, base, "ioremap_uc");
    uc = pm_nonzero_bytes(uncached, scratch, bytes);
    if (frame && uc_pat == 0 && uc > 0)
        memcpy(frame, scratch, bytes);
    if (uncached)
        iounmap(uncached);

    g_smu.pm_table_virt_addr = ioremap_cache(base, bytes);
    wb_after_pat = trace_pm_pte(g_smu.pm_table_virt_addr, base, "ioremap_cache_after");
    wb_after = pm_nonzero_bytes(g_smu.pm_table_virt_addr, scratch, bytes);
    if (frame && wb_after_pat == 6 && wb_after > 0)
        memcpy(frame, scratch, bytes);
    pr_info("lhm_pm_trace %s status=read base=0x%llx bytes=%u wb_before=0 uc=%d wb_after=%d wb_pat=%d uc_pat=%d wb_after_pat=%d\n",
            label, base, bytes, uc, wb_after, wb_pat, uc_pat, wb_after_pat);
    return (struct pm_mapping_samples){uc_pat == 0 ? uc : -1, wb_after_pat == 6 ? wb_after : -1};
}

static void trace_pm_buffer(const u8 __iomem *region, const unsigned char *data,
                            unsigned int bytes, bool refreshed, bool had_mapping, s64 elapsed_us)
{
    unsigned char delayed[0x28c];
    ktime_t started;
    bool first_zero, delayed_zero;

    if (!trace_pinnacle_pm() || bytes != sizeof(delayed))
        return;

    first_zero = !memchr_inv(data, 0, bytes);
    pr_info("lhm_pm_trace copy bytes=%u refreshed=%u all_zero=%u elapsed_us=%lld\n",
            bytes, refreshed, first_zero, elapsed_us);

    if (!first_zero && had_mapping && !g_smu.pm_compared) {
        g_smu.pm_compared = true;
        pr_info("lhm_pm_trace mapping_comparison status=skipped reason=cached_mapping_has_data\n");
    }
    if (!refreshed || !first_zero)
        return;

    /* Recheck the same mapped buffer after this transfer. Do not change
     * the exported sample, issue a second command or map another address.
     */
    started = ktime_get();
    usleep_range(2000, 2500);
    memcpy_fromio(delayed, region, bytes);
    delayed_zero = !memchr_inv(delayed, 0, bytes);
    pr_info("lhm_pm_trace delayed_copy bytes=%u all_zero=%u elapsed_us=%lld\n",
            bytes, delayed_zero, ktime_us_delta(ktime_get(), started));
    usleep_range(18000, 20000);
    memcpy_fromio(delayed, region, bytes);
    pr_info("lhm_pm_trace delayed_copy bytes=%u all_zero=%u elapsed_us=%lld\n",
            bytes, !memchr_inv(delayed, 0, bytes), ktime_us_delta(ktime_get(), started));

    if (had_mapping && !g_smu.pm_compared) {
        g_smu.pm_compared = true;
        if (delayed_zero && !memchr_inv(delayed, 0, bytes))
            trace_pm_mapping(delayed, bytes, "mapping_comparison", NULL);
        else
            pr_info("lhm_pm_trace mapping_comparison status=skipped reason=cached_mapping_has_delayed_data\n");
    }
}

int smu_smn_rw_address(struct pci_dev* dev, u32 address, u32* value, int write) {
    int err;

    // This may work differently for multi-NUMA systems.
    mutex_lock(&amd_pci_mutex);
    err = pci_write_config_dword(dev, SMU_PCI_ADDR_REG, address);

    if (!err) {
        err = (
            write ?
                pci_write_config_dword(dev, SMU_PCI_DATA_REG, *value) :
                pci_read_config_dword(dev, SMU_PCI_DATA_REG, value)
        );

        if (err)
            pr_warn("Error %s SMN address: 0x%x!\n", write ? "writing" : "reading", address);
    }
    else
        pr_warn("Error programming SMN address: 0x%x!\n", address);
    mutex_unlock(&amd_pci_mutex);

    return err;
}

enum smu_return_val smu_read_address(struct pci_dev* dev, u32 address, u32* value) {
    return !smu_smn_rw_address(dev, address, value, 0) ? SMU_Return_OK : SMU_Return_PCIFailed;
}

enum smu_return_val smu_write_address(struct pci_dev* dev, u32 address, u32 value) {
    return !smu_smn_rw_address(dev, address, &value, 1) ? SMU_Return_OK : SMU_Return_PCIFailed;
}

void smu_args_init(smu_req_args_t* args, u32 value) {
    u32 i;

    args->args[0] = value;

    for (i = 1; i < SMU_REQ_MAX_ARGS; i++)
        args->args[i] = 0;
}

static enum smu_return_val send_command(struct pci_dev *dev, u32 op, smu_req_args_t *args,
                                       enum smu_mailbox mailbox, bool strict) {
    u32 retries, tmp, i, rsp_addr, args_addr, cmd_addr;

    // == Pick the correct mailbox address. ==
    switch (mailbox) {
        case MAILBOX_TYPE_RSMU:
            rsp_addr = g_smu.addr_rsmu_mb_rsp;
            cmd_addr = g_smu.addr_rsmu_mb_cmd;
            args_addr = g_smu.addr_rsmu_mb_args;
            break;
        case MAILBOX_TYPE_MP1:
            rsp_addr = g_smu.addr_mp1_mb_rsp;
            cmd_addr = g_smu.addr_mp1_mb_cmd;
            args_addr = g_smu.addr_mp1_mb_args;
            break;
        case MAILBOX_TYPE_HSMP:
            rsp_addr = g_smu.addr_hsmp_mb_rsp;
            cmd_addr = g_smu.addr_hsmp_mb_cmd;
            args_addr = g_smu.addr_hsmp_mb_args;
            break;
        default:
            return SMU_Return_Unsupported;
    }

    // == In the unlikely event a mailbox is undefined, don't even attempt to execute. ==
    if (!rsp_addr || !cmd_addr || !args_addr)
        return SMU_Return_Unsupported;

    pr_debug("SMU Service Request: ID(0x%x) Args(0x%x, 0x%x, 0x%x, 0x%x, 0x%x, 0x%x)",
        op, args->s.arg0, args->s.arg1, args->s.arg2, args->s.arg3, args->s.arg4, args->s.arg5);

    mutex_lock(&amd_smu_mutex);

    // Step 1: Wait until the RSP register is non-zero.
    retries = smu_timeout_attempts;
    do
        if (smu_read_address(dev, rsp_addr, &tmp) != SMU_Return_OK) {
            mutex_unlock(&amd_smu_mutex);
            pr_warn("Failed to perform initial probe on SMU RSP!\n");

            return SMU_Return_PCIFailed;
        }
    while (tmp == 0 && retries--);

    // Step 1.b: A command is still being processed meaning
    //  a new command cannot be issued.
    if (!tmp && (strict || !retries)) {
        mutex_unlock(&amd_smu_mutex);
        pr_debug("SMU Service Request Failed: Timeout on initial wait for mailbox availability.");

        return SMU_Return_CommandTimeout;
    }

    // Step 2: Write zero (0) to the RSP register.
    if (smu_write_address(dev, rsp_addr, 0) != SMU_Return_OK && strict)
        goto pci_failed;

    // Step 3: Write the argument(s) into the argument register(s).
    for (i = 0; i < SMU_REQ_MAX_ARGS; i++)
        if (smu_write_address(dev, args_addr + (i * 4), args->args[i]) != SMU_Return_OK && strict)
            goto pci_failed;

    // Step 4: Write the message Id into the Message ID register.
    if (smu_write_address(dev, cmd_addr, op) != SMU_Return_OK && strict)
        goto pci_failed;

    // Step 5: Wait until the Response register is non-zero.
    if (strict)
        retries = smu_timeout_attempts;
    do
        if (smu_read_address(dev, rsp_addr, &tmp) != SMU_Return_OK) {
            mutex_unlock(&amd_smu_mutex);
            pr_warn("Failed to perform probe on SMU RSP!\n");

            return SMU_Return_PCIFailed;
        }
    while(tmp == 0 && retries--);

    // Step 6: If the Response register contains OK, then SMU has finished processing
    //  the message.
    if (tmp != SMU_Return_OK && (strict || !retries)) {
        mutex_unlock(&amd_smu_mutex);

        // The RSP register is still 0, the SMU is still processing the request or has frozen.
        // Either way the command has timed out so indicate as such.
        if (!tmp) {
            pr_debug("SMU Service Request Failed: Timeout on command (0x%x) after %d attempts.",
                op, smu_timeout_attempts);

            return SMU_Return_CommandTimeout;
        }

        pr_debug("SMU Service Request Failed: Response %Xh was unexpected.", tmp);
        return tmp;
    }

    // Step 7: If a return argument is expected, the Argument register may be read
    //  at this time.
    if (strict) {
        if (op != 0x0a && op != 0x0e && smu_read_address(dev, args_addr, &args->s.arg0) != SMU_Return_OK)
            goto pci_failed;
        if (op == 0x0c && smu_read_address(dev, args_addr + sizeof(u32), &args->s.arg1) != SMU_Return_OK)
            goto pci_failed;
        mutex_unlock(&amd_smu_mutex);
        return SMU_Return_OK;
    }
    for (i = 0; i < SMU_REQ_MAX_ARGS; i++)
        if (smu_read_address(dev, args_addr + (i * 4), &args->args[i]) != SMU_Return_OK)
            pr_warn("Failed to fetch SMU ARG [%d]!\n", i);

    mutex_unlock(&amd_smu_mutex);

    pr_debug("SMU Service Response: ID(0x%x) Args(0x%x, 0x%x, 0x%x, 0x%x, 0x%x, 0x%x)",
        op, args->s.arg0, args->s.arg1, args->s.arg2, args->s.arg3, args->s.arg4, args->s.arg5);

    return SMU_Return_OK;

pci_failed:
    mutex_unlock(&amd_smu_mutex);
    return SMU_Return_PCIFailed;
}

enum smu_return_val smu_send_command(struct pci_dev *dev, u32 op, smu_req_args_t *args,
                                     enum smu_mailbox mailbox)
{
    return send_command(dev, op, args, mailbox, false);
}

int smu_resolve_cpu_class(struct pci_dev* dev) {
    u32 cpuid, cpu_family, cpu_model, stepping, pkg_type;

    // https://en.wikichip.org/wiki/amd/cpuid
    // Res. + ExtFamily + ExtModel + Res. + BaseFamily + BaseModel + Stepping
    // See: CPUID_Fn00000001_EAX
    cpuid = cpuid_eax(0x00000001);

    cpu_family = ((cpuid & 0xf00) >> 8) + ((cpuid & 0xff00000) >> 20);
    cpu_model = ((cpuid & 0xf0000) >> 12) + ((cpuid & 0xf0) >> 4);
    stepping = cpuid & 0xf;

    // Combines "PkgType" and "Reserved"
    // See: CPUID_Fn80000001_EBX
    pkg_type = cpuid_ebx(0x80000001) >> 28;

    pr_info("CPUID: family 0x%X, model 0x%X, stepping 0x%X, package 0x%X",
             cpu_family, cpu_model, stepping, pkg_type);

    // Zen / Zen+ / Zen2
    if (cpu_family == 0x17) {
        switch(cpu_model) {
            case 0x01:
                if (pkg_type == 7)
                    g_smu.codename = CODENAME_THREADRIPPER;
                else if (pkg_type == 4)
                    g_smu.codename = CODENAME_NAPLES;
                else
                    g_smu.codename = CODENAME_SUMMITRIDGE;
                break;
            case 0x08:
                if (pkg_type == 7 || pkg_type == 4)
                    g_smu.codename = CODENAME_COLFAX;
                else
                    g_smu.codename = CODENAME_PINNACLERIDGE;
                break;
            case 0x11:
                g_smu.codename = CODENAME_RAVENRIDGE;
                break;
            case 0x18:
                if (pkg_type == 2)
                    g_smu.codename = CODENAME_RAVENRIDGE2;
                else
                    g_smu.codename = CODENAME_PICASSO;
                break;
            case 0x20:
                g_smu.codename = CODENAME_DALI;
                break;
            case 0x31:
                g_smu.codename = CODENAME_CASTLEPEAK;
                break;
            case 0x60:
                g_smu.codename = CODENAME_RENOIR;
                break;
            case 0x68:
                g_smu.codename = CODENAME_LUCIENNE;
                break;
            case 0x71:
                g_smu.codename = CODENAME_MATISSE;
                break;
            case 0x90:
                g_smu.codename = CODENAME_VANGOGH;
                break;
            default:
                pr_err("CPUID: Unknown Zen/Zen+/Zen2 processor model: 0x%X (CPUID: 0x%08X)", cpu_model, cpuid);
                return -2;
        }
        return 0;
    }

    // Zen3 (model IDs for unreleased silicon not confirmed yet).
    else if (cpu_family == 0x19) {
        switch(cpu_model) {
            case 0x01:
                g_smu.codename = CODENAME_MILAN;
                break;
            case 0x08:
                g_smu.codename = CODENAME_CHAGALL;
                break;
            case 0x20:
            case 0x21:
                g_smu.codename = CODENAME_VERMEER;
                break;
            case 0x40:
                g_smu.codename = CODENAME_REMBRANDT;
                break;
            case 0x50:
                g_smu.codename = CODENAME_CEZANNE;
                break;
            case 0x61:
                g_smu.codename = CODENAME_RAPHAEL;
                break;
            default:
                pr_err("CPUID: Unknown Zen3/4 processor model: 0x%X (CPUID: 0x%08X)", cpu_model, cpuid);
                return -2;
        }
        return 0;
    }

    else {
        pr_err("CPUID: failed to detect Zen/Zen+/Zen2/Zen3 processor family (%Xh).", cpu_family);
        return -1;
    }
}

int smu_init(struct pci_dev* dev) {
    // This really should never be called twice however in case it is, consider it initialized.
    if (g_smu.codename != CODENAME_UNDEFINED)
        return 0;

    if (smu_resolve_cpu_class(dev))
        return -ENODEV;

    // Detect RSMU mailbox address.
    switch (g_smu.codename) {
        case CODENAME_CASTLEPEAK:
        case CODENAME_MATISSE:
        case CODENAME_VERMEER:
        case CODENAME_MILAN:
        case CODENAME_CHAGALL:
        case CODENAME_RAPHAEL:
            g_smu.addr_rsmu_mb_cmd  = 0x3B10524;
            g_smu.addr_rsmu_mb_rsp  = 0x3B10570;
            g_smu.addr_rsmu_mb_args = 0x3B10A40;
            goto LOG_RSMU;
        case CODENAME_COLFAX:
        case CODENAME_NAPLES:
        case CODENAME_SUMMITRIDGE:
        case CODENAME_THREADRIPPER:
        case CODENAME_PINNACLERIDGE:
            g_smu.addr_rsmu_mb_cmd  = 0x3B1051C;
            g_smu.addr_rsmu_mb_rsp  = 0x3B10568;
            g_smu.addr_rsmu_mb_args = 0x3B10590;
            goto LOG_RSMU;
        case CODENAME_RENOIR:
        case CODENAME_LUCIENNE:
        case CODENAME_PICASSO:
        case CODENAME_CEZANNE:
        case CODENAME_RAVENRIDGE:
        case CODENAME_RAVENRIDGE2:
        case CODENAME_DALI:
            g_smu.addr_rsmu_mb_cmd  = 0x3B10A20;
            g_smu.addr_rsmu_mb_rsp  = 0x3B10A80;
            g_smu.addr_rsmu_mb_args = 0x3B10A88;
            goto LOG_RSMU;
        case CODENAME_VANGOGH:
        case CODENAME_REMBRANDT:
            pr_debug("RSMU Mailbox: Not supported or unknown, disabling use.");
            goto MP1_DETECT;
        default:
            pr_err("Unknown processor codename: %d", g_smu.codename);
            return -ENODEV;
    }

LOG_RSMU:
    pr_debug("RSMU Mailbox: (cmd: 0x%X, rsp: 0x%X, args: 0x%X)",
        g_smu.addr_rsmu_mb_cmd, g_smu.addr_rsmu_mb_rsp, g_smu.addr_rsmu_mb_args);

    // Detect HSMP mailbox address.
    switch (g_smu.codename) {
        case CODENAME_CASTLEPEAK:
        case CODENAME_MATISSE:
        case CODENAME_VERMEER:
        case CODENAME_MILAN:
        case CODENAME_CHAGALL:
        case CODENAME_RAPHAEL:
            g_smu.addr_hsmp_mb_cmd = 0x3B10534;
            g_smu.addr_hsmp_mb_rsp = 0x3B10980;
            g_smu.addr_hsmp_mb_args = 0x3B109E0;
            goto LOG_HSMP;
        case CODENAME_CEZANNE:
        case CODENAME_COLFAX:
        case CODENAME_NAPLES:
        case CODENAME_SUMMITRIDGE:
        case CODENAME_THREADRIPPER:
        case CODENAME_PINNACLERIDGE:
        case CODENAME_RENOIR:
        case CODENAME_LUCIENNE:
        case CODENAME_PICASSO:
        case CODENAME_RAVENRIDGE:
        case CODENAME_RAVENRIDGE2:
        case CODENAME_DALI:
        case CODENAME_VANGOGH:
        case CODENAME_REMBRANDT:
            goto MP1_DETECT;
        default:
            pr_err("Unknown processor codename: %d", g_smu.codename);
            return -ENODEV;
    }

LOG_HSMP:
    pr_debug("HSMP Mailbox: (cmd: 0x%X, rsp: 0x%X, args: 0x%X)",
        g_smu.addr_hsmp_mb_cmd, g_smu.addr_hsmp_mb_rsp, g_smu.addr_hsmp_mb_args);


MP1_DETECT:
    // Detect MP1 SMU mailbox address.
    switch (g_smu.codename) {
        case CODENAME_COLFAX:
        case CODENAME_NAPLES:
        case CODENAME_SUMMITRIDGE:
        case CODENAME_THREADRIPPER:
        case CODENAME_PINNACLERIDGE:
            g_smu.mp1_if_ver        = IF_VERSION_9;
            g_smu.addr_mp1_mb_cmd   = 0x3B10528;
            g_smu.addr_mp1_mb_rsp   = 0x3B10564;
            g_smu.addr_mp1_mb_args  = 0x3B10598;
            break;
        case CODENAME_PICASSO:
        case CODENAME_RAVENRIDGE:
        case CODENAME_RAVENRIDGE2:
        case CODENAME_DALI:
            g_smu.mp1_if_ver        = IF_VERSION_10;
            g_smu.addr_mp1_mb_cmd   = 0x3B10528;
            g_smu.addr_mp1_mb_rsp   = 0x3B10564;
            g_smu.addr_mp1_mb_args  = 0x3B10998;
            break;
        case CODENAME_MATISSE:
        case CODENAME_VERMEER:
        case CODENAME_CASTLEPEAK:
        case CODENAME_MILAN:
        case CODENAME_CHAGALL:
        case CODENAME_RAPHAEL:
            g_smu.mp1_if_ver        = IF_VERSION_11;
            g_smu.addr_mp1_mb_cmd   = 0x3B10530;
            g_smu.addr_mp1_mb_rsp   = 0x3B1057C;
            g_smu.addr_mp1_mb_args  = 0x3B109C4;
            break;
        case CODENAME_RENOIR:
        case CODENAME_LUCIENNE:
        case CODENAME_CEZANNE:
            g_smu.mp1_if_ver        = IF_VERSION_12;
            g_smu.addr_mp1_mb_cmd   = 0x3B10528;
            g_smu.addr_mp1_mb_rsp   = 0x3B10564;
            g_smu.addr_mp1_mb_args  = 0x3B10998;
            break;
        case CODENAME_VANGOGH:
        case CODENAME_REMBRANDT:
            g_smu.mp1_if_ver       = IF_VERSION_13;
            g_smu.addr_mp1_mb_cmd   = 0x3B10528;
            g_smu.addr_mp1_mb_rsp   = 0x3B10578;
            g_smu.addr_mp1_mb_args  = 0x3B10998;
            break;
        default:
            pr_err("Unknown processor codename: %d", g_smu.codename);
            return -ENODEV;
    }

    pr_debug("MP1 Mailbox: (cmd: 0x%X, rsp: 0x%X, args: 0x%X)",
        g_smu.addr_mp1_mb_cmd, g_smu.addr_mp1_mb_rsp, g_smu.addr_mp1_mb_args);

    pr_info("Family Codename: %s",
        getCodeName(g_smu.codename));

    return 0;
}

const char* getCodeName(enum smu_processor_codename codename) 
{
   switch (codename) 
   {
      case CODENAME_COLFAX: return "Colfax";
      case CODENAME_RENOIR: return "Renoir";
      case CODENAME_PICASSO: return "Picasso";
      case CODENAME_MATISSE: return "Matisse";
      case CODENAME_THREADRIPPER: return "ThreadRipper";
      case CODENAME_CASTLEPEAK: return "CastelPeak";
      case CODENAME_RAVENRIDGE: return "RavenRidge";
      case CODENAME_RAVENRIDGE2: return "RavenRidge2";
      case CODENAME_SUMMITRIDGE: return "SummitRidge";
      case CODENAME_PINNACLERIDGE: return "PinnacleRidge";
      case CODENAME_REMBRANDT: return "Rembrandt";
      case CODENAME_VERMEER: return "Vermeer";
      case CODENAME_VANGOGH: return "VanGogh";
      case CODENAME_CEZANNE: return "Cezanne";
      case CODENAME_MILAN: return "Milan";
      case CODENAME_DALI: return "Dali";
      case CODENAME_LUCIENNE: return "Lucienne";
      case CODENAME_NAPLES: return "Naples";
      case CODENAME_CHAGALL: return "Chagall";
      case CODENAME_RAPHAEL: return "Raphael";
      default: return "Undefined";
   }
}
void smu_cleanup(void) {
    // Unmap DRAM Base if required after SMU use.
    if (g_smu.pm_table_virt_addr) {
        iounmap(g_smu.pm_table_virt_addr);
        g_smu.pm_table_virt_addr = NULL;
    }

    if (g_smu.pm_table_virt_addr_alt) {
        iounmap(g_smu.pm_table_virt_addr_alt);
        g_smu.pm_table_virt_addr_alt = NULL;
    }

    // Set SMU state to uninitialized, requiring a call to smu_init() again.
    g_smu.codename = CODENAME_UNDEFINED;
}

enum smu_processor_codename smu_get_codename(void) {
    return g_smu.codename;
}

u32 smu_get_version(struct pci_dev* dev, enum smu_mailbox mb) {
    smu_req_args_t args;
    u32 ret;

    // First value is always 1.
    smu_args_init(&args, 1);

    // OP 0x02 is consistent with all platforms meaning
    //  it can be used directly.
    ret = smu_send_command(dev, 0x02, &args, mb);
    if (ret != SMU_Return_OK)
        return ret;

    if (mb == MAILBOX_TYPE_MP1)
        g_smu.mp1_firmware_version = args.s.arg0;
    return args.s.arg0;
}

enum smu_if_version smu_get_mp1_if_version(void) {
    return g_smu.mp1_if_ver;
}

u64 smu_get_dram_base_address(struct pci_dev* dev) {
    u32 fn[3], ret, parts[2];
    smu_req_args_t args;

    const enum smu_mailbox type = MAILBOX_TYPE_RSMU;

    smu_args_init(&args, 0);

    switch (g_smu.codename) {
        case CODENAME_NAPLES:
        case CODENAME_SUMMITRIDGE:
        case CODENAME_THREADRIPPER:
            fn[0] = 0xa;
            goto BASE_ADDR_CLASS_1;
        case CODENAME_VERMEER:
        case CODENAME_MATISSE:
        case CODENAME_CASTLEPEAK:
        case CODENAME_MILAN:
        case CODENAME_CHAGALL:
            fn[0] = 0x06;
            goto BASE_ADDR_CLASS_1;
        case CODENAME_RAPHAEL:
            fn[0] = 0x04;
            goto BASE_ADDR_CLASS_1;
        case CODENAME_RENOIR:
        case CODENAME_LUCIENNE:
        case CODENAME_CEZANNE:
            fn[0] = 0x66;
            goto BASE_ADDR_CLASS_1;
        case CODENAME_COLFAX:
        case CODENAME_PINNACLERIDGE:
            fn[0] = 0x0b;
            fn[1] = 0x0c;
            goto BASE_ADDR_CLASS_2;
        case CODENAME_DALI:
        case CODENAME_PICASSO:
        case CODENAME_RAVENRIDGE:
        case CODENAME_RAVENRIDGE2:
            fn[0] = 0x0a;
            fn[1] = 0x3d;
            fn[2] = 0x0b;
            goto BASE_ADDR_CLASS_3;
        default:
            return SMU_Return_Unsupported;
    }

BASE_ADDR_CLASS_1:
    args.s.arg0 = args.s.arg1 = 1;
    ret = smu_send_command(dev, fn[0], &args, type);

    return ret != SMU_Return_OK ? ret : args.s.arg0 | ((u64)args.s.arg1 << 32);

BASE_ADDR_CLASS_2:
    ret = smu_send_command(dev, fn[0], &args, type);
    if (trace_pinnacle_pm())
        pr_info("lhm_pm_trace address_prepare opcode=0x%x reply=0x%x args0=0x%x args1=0x%x\n",
                fn[0], ret, args.s.arg0, args.s.arg1);
    if (ret != SMU_Return_OK)
        return ret;

    smu_args_init(&args, 0);
    ret = smu_send_command(dev, fn[1], &args, type);
    if (trace_pinnacle_pm()) {
        pr_info("lhm_pm_trace address_query opcode=0x%x reply=0x%x args0=0x%x args1=0x%x\n",
                fn[1], ret, args.s.arg0, args.s.arg1);
        if (ret == SMU_Return_OK && (args.s.arg1 || args.s.arg0 < SZ_1M ||
                                     !IS_ALIGNED(args.s.arg0, sizeof(u32)) ||
                                     args.s.arg0 > U32_MAX - (0x28c - 1))) {
            pr_info("lhm_pm_trace mapping_comparison status=skipped reason=unqualified_smu_address\n");
            return SMU_Return_MappedError;
        }
    }

    return ret != SMU_Return_OK ? ret : args.s.arg0;

BASE_ADDR_CLASS_3:
    // == Part 1 ==
    args.s.arg0 = 3;
    ret = smu_send_command(dev, fn[0], &args, type);
    if (ret != SMU_Return_OK)
        return ret;

    smu_args_init(&args, 3);
    ret = smu_send_command(dev, fn[2], &args, type);
    if (ret != SMU_Return_OK)
        return ret;

    // 1st Base.
    parts[0] = args.s.arg0;
    // == Part 1 End ==

    // == Part 2 ==
    smu_args_init(&args, 3);
    ret = smu_send_command(dev, fn[1], &args, type);
    if (ret != SMU_Return_OK)
        return ret;

    smu_args_init(&args, 5);
    ret = smu_send_command(dev, fn[0], &args, type);
    if (ret != SMU_Return_OK)
        return ret;

    smu_args_init(&args, 5);
    ret = smu_send_command(dev, fn[2], &args, type);
    if (ret != SMU_Return_OK)
        return ret;

    // 2nd base.
    parts[1] = args.s.arg0;
    // == Part 2 End ==

    return (u64)parts[1] << 32 | parts[0];
}

enum smu_return_val smu_transfer_table_to_dram(struct pci_dev* dev) {
    smu_req_args_t args;
    u32 fn, input;
    enum smu_return_val ret;

    /**
     * Probes (updates) the PM Table.
     * SMC Message corresponds to TransferTableSmu2Dram.
     * Physically mapped at the DRAM Base address(es).
     */

    // Arg[0] here specifies the PM table when set to 0.
    // For GPU ASICs, it seems there's more tables that can be found but for CPUs,
    //  it seems this value is ignored.
    smu_args_init(&args, 0);

    switch (g_smu.codename) {
        case CODENAME_SUMMITRIDGE:
        case CODENAME_THREADRIPPER:
        case CODENAME_NAPLES:
            fn = 0x0a;
            break;
        case CODENAME_CASTLEPEAK:
        case CODENAME_MATISSE:
        case CODENAME_VERMEER:
        case CODENAME_MILAN:
        case CODENAME_CHAGALL:
            fn = 0x05;
            break;
        case CODENAME_RAPHAEL:
            fn = 0x03;
            break;
        case CODENAME_CEZANNE:
            fn = 0x65;
            break;
        case CODENAME_RENOIR:
        case CODENAME_LUCIENNE:
            args.s.arg0 = 3;
            fn = 0x65;
            break;
        case CODENAME_COLFAX:
        case CODENAME_PINNACLERIDGE:
        case CODENAME_PICASSO:
        case CODENAME_RAVENRIDGE:
        case CODENAME_RAVENRIDGE2:
            args.s.arg0 = 3;
            fn = 0x3d;
            break;
        default:
            return SMU_Return_Unsupported;
    }

    input = args.s.arg0;
    ret = smu_send_command(dev, fn, &args, MAILBOX_TYPE_RSMU);
    if (trace_pinnacle_pm())
        pr_info("lhm_pm_trace transfer opcode=0x%x arg0=%u reply=0x%x args0=0x%x args1=0x%x\n",
                fn, input, ret, args.s.arg0, args.s.arg1);
    return ret;
}

enum smu_return_val smu_transfer_2nd_table_to_dram(struct pci_dev* dev) {
    smu_req_args_t args;
    u32 fn;

    /**
     * Probes (updates) the secondary PM Table.
     * SMC Message corresponds to TransferTableSmu2Dram.
     * Physically mapped at the DRAM Base address(es).
     */

    // Arg[0] here specifies the PM table when set to 0.
    // For GPU ASICs, it seems there's more tables that can be found but for CPUs,
    //  it seems this value is ignored.
    smu_args_init(&args, 0);

    switch (g_smu.codename) {
        case CODENAME_COLFAX:
        case CODENAME_PINNACLERIDGE:
        case CODENAME_PICASSO:
        case CODENAME_RAVENRIDGE:
        case CODENAME_RAVENRIDGE2:
            args.s.arg0 = 5;
            fn = 0x3d;
            break;
        case CODENAME_SUMMITRIDGE:
        case CODENAME_THREADRIPPER:
        case CODENAME_NAPLES:
        case CODENAME_CASTLEPEAK:
        case CODENAME_MATISSE:
        case CODENAME_VERMEER:
        case CODENAME_MILAN:
        case CODENAME_CEZANNE:
        case CODENAME_RENOIR:
        case CODENAME_LUCIENNE:
        default:
            return SMU_Return_Unsupported;
    }

    return smu_send_command(dev, fn, &args, MAILBOX_TYPE_RSMU);
}


enum smu_return_val smu_get_pm_table_version(struct pci_dev* dev, u32* version) {
    enum smu_return_val ret;
    smu_req_args_t args;
    u32 fn;

    /**
     * For some codenames, there are different PM tables for each chip.
     * SMC Message corresponds to TableVersionId.
     * Based on AGESA FW revision.
     */
    switch (g_smu.codename) {
        case CODENAME_RAVENRIDGE:
        case CODENAME_PICASSO:
            fn = 0x0c;
            break;
        case CODENAME_CASTLEPEAK:
        case CODENAME_MATISSE:
        case CODENAME_VERMEER:
        case CODENAME_MILAN:
        case CODENAME_CHAGALL:
            fn = 0x08;
            break;
        case CODENAME_RAPHAEL:
            fn = 0x05;
            break;
        case CODENAME_RENOIR:
        case CODENAME_LUCIENNE:
        case CODENAME_CEZANNE:
            fn = 0x06;
            break;
        case CODENAME_COLFAX:
        case CODENAME_PINNACLERIDGE:
            // Ryzen Master sends this command when preparing its parameter list,
            // although the return value is overwritten immediately afterwards.
            // Might not be needed afterall.
            fn = 0x0e;
            break;
        default:
            return SMU_Return_Unsupported;
    }

    smu_args_init(&args, 0);

    ret = smu_send_command(dev, fn, &args, MAILBOX_TYPE_RSMU);
    *version = args.s.arg0;
    if (trace_pinnacle_pm())
        pr_info("lhm_pm_trace version_query opcode=0x%x reply=0x%x args0=0x%x\n",
                fn, ret, *version);

    return ret;
}

u32 smu_update_pmtable_size(u32 version) {
    // These sizes are actually accurate and not just "guessed".
    // Source: Ryzen Master.
    switch (g_smu.codename) {
        case CODENAME_MATISSE:
            switch (version) {
                case 0x240902:
                    g_smu.pm_dram_map_size = 0x514;
                    break;
                case 0x240903:
                    g_smu.pm_dram_map_size = 0x518;
                    break;
                case 0x240802:
                    g_smu.pm_dram_map_size = 0x7E0;
                    break;
                case 0x240803:
                    g_smu.pm_dram_map_size = 0x7E4;
                    break;
                default:
                UNKNOWN_PM_TABLE_VERSION:
                    return SMU_Return_Unsupported;
            }
            break;
        case CODENAME_VERMEER:
        case CODENAME_CHAGALL:
            switch (version) {
                case 0x2D0903:
                    g_smu.pm_dram_map_size = 0x594;
                    break;
                case 0x380904:
                    g_smu.pm_dram_map_size = 0x5A4;
                    break;
                case 0x380005: // 64
                    g_smu.pm_dram_map_size = 0x1BB0;
                    break;
                case 0x380505: // 32
                    g_smu.pm_dram_map_size = 0xF30;
                    break;
                case 0x380605: // 24
                    g_smu.pm_dram_map_size = 0xC10;
                    break;
                case 0x380705: // 16
                    g_smu.pm_dram_map_size = 0x8F0;
                    break;
                case 0x380905: // 8
                    g_smu.pm_dram_map_size = 0x5D0;
                    break;
                case 0x2D0803:
                    g_smu.pm_dram_map_size = 0x894;
                    break;
                case 0x380804:
                    g_smu.pm_dram_map_size = 0x8A4;
                    break;
                case 0x380805:
                    g_smu.pm_dram_map_size = 0x8F0;
                    break;
                default:
                    goto UNKNOWN_PM_TABLE_VERSION;
            }
            break;
        case CODENAME_CASTLEPEAK:
            switch (version) {
                case 0x240003:
                    g_smu.pm_dram_map_size = 0x18AC;
                    break;
                case 0x240503:
                    g_smu.pm_dram_map_size = 0xD7C;
                    break;
                case 0x240603:
                    g_smu.pm_dram_map_size = 0xAB0;
                    break;
                case 0x240703:
                case 0x240803:
                    g_smu.pm_dram_map_size = 0x7E4;
                    break;
                case 0x240903:
                    g_smu.pm_dram_map_size = 0x518;
                    break;
                default:
                    goto UNKNOWN_PM_TABLE_VERSION;
            }
            break;
        case CODENAME_MILAN:
            switch (version) {
                case 0x2D0008:
                    g_smu.pm_dram_map_size = 0x1AB0;
                    break;
                default:
                    goto UNKNOWN_PM_TABLE_VERSION;
            }
            break;
        case CODENAME_RENOIR:
        case CODENAME_LUCIENNE:
            switch (version) {
                case 0x370000:
                    g_smu.pm_dram_map_size = 0x794;
                    break;
                case 0x370001:
                    g_smu.pm_dram_map_size = 0x884;
                    break;
                case 0x370002:
                case 0x370003:
                    g_smu.pm_dram_map_size = 0x88C;
                    break;
                case 0x370004:
                    g_smu.pm_dram_map_size = 0x8AC;
                    break;
                case 0x370005:
                    g_smu.pm_dram_map_size = 0x8F0;
                    break;
                default:
                    goto UNKNOWN_PM_TABLE_VERSION;
            }
            break;
        case CODENAME_CEZANNE:
            switch (version) {
                case 0x400005:
                    g_smu.pm_dram_map_size = 0x944;
                    break;
                default:
                    goto UNKNOWN_PM_TABLE_VERSION;
            }
            break;
        case CODENAME_PICASSO:
        case CODENAME_RAVENRIDGE:
        case CODENAME_RAVENRIDGE2:
            // These codenames have two PM tables, a larger (primary) one and a smaller one.
            // The size is always fixed to 0x608 and 0xA4 bytes each.
            // Source: Ryzen Master.
            g_smu.pm_dram_map_size_alt = 0xA4;
            g_smu.pm_dram_map_size = 0x608 + g_smu.pm_dram_map_size_alt;

            // Split DRAM base into high/low values.
            g_smu.pm_dram_base_alt = g_smu.pm_dram_base >> 32;
            g_smu.pm_dram_base &= 0xFFFFFFFF;
            break;
        case CODENAME_RAPHAEL:
            switch (version) {
                case 0x540104:
                    g_smu.pm_dram_map_size = 0x6A8;
                    break;
                case 0x000400:
                    g_smu.pm_dram_map_size = 0x948;
                    break;
                default:
                    goto UNKNOWN_PM_TABLE_VERSION;
            }
            break;
        case CODENAME_PINNACLERIDGE:
            // Seems legit.
            g_smu.pm_dram_map_size = 0x28C;
            break;
        case CODENAME_COLFAX:
        case CODENAME_THREADRIPPER:
        case CODENAME_SUMMITRIDGE:
            // We don't actually know, assume it takes one memory page.
            g_smu.pm_dram_map_size = 0xFFC;
            break;
        default:
            return SMU_Return_Unsupported;
    }

    return SMU_Return_OK;
}

static enum smu_return_val read_pm_table(struct pci_dev* dev, unsigned char* dst, size_t* len) {
    u32 ret, version, size;
    bool refreshed = false;
    ktime_t transferred_at = 0;
    const bool had_mapping = g_smu.pm_table_virt_addr != NULL;

    // The DRAM base does not change after boot meaning it only needs to be
    //  fetched once.
    // From testing, it also seems they are always mapped to the same address as well,
    //  at least when running the same AGESA version.
    if (g_smu.pm_dram_base == 0 || g_smu.pm_dram_map_size == 0) {
        g_smu.pm_dram_base = smu_get_dram_base_address(dev);

        // Verify returned value isn't an SMU return value.
        if (g_smu.pm_dram_base < 0xFF && g_smu.pm_dram_base >= 0) {
            pr_err("Unable to receive the DRAM base address: %X", (u8)g_smu.pm_dram_base);
            return g_smu.pm_dram_base;
        }

        // Should help us catch where we missed table version initialization in the future.
        version = 0xDEADC0DE;
        ret = smu_get_pm_table_version(dev, &version);
        if (ret != SMU_Return_OK && ret != SMU_Return_Unsupported) {
            // Some chips don't need this and would return Unsupported, ignore that.
            pr_err("Failed to get PM Table version with error: %X\n", ret);
            return ret;
        }

        ret = smu_update_pmtable_size(version);
        if (ret != SMU_Return_OK) {
            pr_err("Unknown PM table version: 0x%08X", version);
            return ret;
        }

        pr_debug("Determined PM mapping size as (%xh,%xh) bytes.",
            g_smu.pm_dram_map_size, g_smu.pm_dram_map_size_alt);
    }

    // Validate output buffer size.
    // N.B. In the case of Picasso/RavenRidge 2, we include the secondary PM Table size as well
    if (*len < g_smu.pm_dram_map_size) {
        pr_warn("Insufficient buffer size for PM table read: %lu < %d version: 0x%X",
            *len, g_smu.pm_dram_map_size, version);

        *len = g_smu.pm_dram_map_size;
        return SMU_Return_InsufficientSize;
    }

    // Clamp output size
    *len = g_smu.pm_dram_map_size;

    // Check if we should tell the SMU to refresh the table via jiffies.
    // Use a minimum interval of 1 ms.
    if (!g_smu.pm_jiffies || time_after(jiffies, g_smu.pm_jiffies + msecs_to_jiffies(1))) {
        g_smu.pm_jiffies = jiffies;

        ret = smu_transfer_table_to_dram(dev);
        if (ret != SMU_Return_OK)
            return ret;
        refreshed = true;
        if (trace_pinnacle_pm())
            transferred_at = ktime_get();

        if (g_smu.pm_dram_map_size_alt) {
            ret = smu_transfer_2nd_table_to_dram(dev);
            if (ret != SMU_Return_OK)
                return ret;
        }
    }

    // Primary PM Table size
    size = g_smu.pm_dram_map_size - g_smu.pm_dram_map_size_alt;

    // We only map the DRAM base(s) once for use.
    if (g_smu.pm_table_virt_addr == NULL) {
        if (trace_pinnacle_pm())
            trace_pm_range(g_smu.pm_dram_base, size);
        // From Linux documentation, it seems we should use _cache() for ioremap().
        g_smu.pm_table_virt_addr = ioremap_cache(g_smu.pm_dram_base, size);
        if (trace_pinnacle_pm()) {
            pr_info("lhm_pm_trace mapping method=ioremap_cache base=0x%llx bytes=%u mapped=%u\n",
                    g_smu.pm_dram_base, size, g_smu.pm_table_virt_addr != NULL);
            trace_pm_pte(g_smu.pm_table_virt_addr, g_smu.pm_dram_base, "ioremap_cache");
        }

        if (g_smu.pm_table_virt_addr == NULL) {
            pr_err("Failed to map DRAM base: %llX (0x%X B)", g_smu.pm_dram_base, size);
            return SMU_Return_MappedError;
        }

        // In Picasso/RavenRidge 2, we map the secondary (high) address as well.
        if (g_smu.pm_dram_map_size_alt) {
            g_smu.pm_table_virt_addr_alt = ioremap_cache(
                g_smu.pm_dram_base_alt,
                g_smu.pm_dram_map_size_alt
            );

            if (g_smu.pm_table_virt_addr_alt == NULL) {
                pr_err("Failed to map DRAM alt base: %X (0x%X B)", g_smu.pm_dram_base_alt, g_smu.pm_dram_map_size_alt);
                return SMU_Return_MappedError;
            }
        }
    }

    // memcpy() seems to work as well but according to Linux, for physically mapped addresses,
    //  we should use _fromio().
    memcpy_fromio(dst, g_smu.pm_table_virt_addr, size);
    if (trace_pinnacle_pm())
        trace_pm_buffer(g_smu.pm_table_virt_addr, dst, size, refreshed, had_mapping,
                        refreshed ? ktime_us_delta(ktime_get(), transferred_at) : -1);

    // Append secondary table if required.
    if (g_smu.pm_dram_map_size_alt)
        memcpy_fromio(dst + size, g_smu.pm_table_virt_addr_alt, g_smu.pm_dram_map_size_alt);

    return SMU_Return_OK;
}

enum smu_return_val smu_read_pm_table(struct pci_dev *dev, unsigned char *dst, size_t *len)
{
    enum smu_return_val ret;

    if (!trace_pinnacle_pm())
        return read_pm_table(dev, dst, len);

    mutex_lock(&lhm_pm_read_mutex);
    ret = g_smu.pm_protocol_attempted ? SMU_Return_Unsupported : read_pm_table(dev, dst, len);
    mutex_unlock(&lhm_pm_read_mutex);
    return ret;
}

static bool desktop_profile_matches(struct pci_dev *dev)
{
    return g_smu.codename == CODENAME_PINNACLERIDGE && !boot_cpu_has(X86_FEATURE_HYPERVISOR) &&
        boot_cpu_data.x86_vendor == X86_VENDOR_AMD && boot_cpu_data.x86 == 0x17 &&
        boot_cpu_data.x86_model == 0x08 && boot_cpu_data.x86_stepping == 2 &&
        !strcmp(boot_cpu_data.x86_model_id, "AMD Ryzen 7 2700X Eight-Core Processor") &&
        dmi_match(DMI_BOARD_VENDOR, "ASUSTeK COMPUTER INC.") &&
        dmi_match(DMI_BOARD_NAME, "ROG STRIX B350-F GAMING") && dmi_match(DMI_BIOS_VERSION, "6203") &&
        dev->vendor == PCI_VENDOR_ID_AMD && dev->device == 0x1450 && pci_domain_nr(dev->bus) == 0 &&
        dev->bus->number == 0 && dev->devfn == PCI_DEVFN(0, 0);
}

static ssize_t probe_desktop_pm_transfer(struct pci_dev *dev, char *buff)
{
    unsigned char scratch[0x28c], *frame;
    const u64 base = g_smu.pm_dram_base;
    const u8 __iomem *region = g_smu.pm_table_virt_addr;
    struct pm_mapping_samples mapping = {-2, -2};
    const char *refusal, *sample;
    smu_req_args_t args;
    enum smu_return_val pm_id_reply, reply;
    u32 pm_id;
    int immediate, after_2ms, after_22ms, pat, header;
    char *end;

    BUILD_BUG_ON(2 * sizeof(scratch) + 512 >= PAGE_SIZE);

    if (!trace_pinnacle_pm() || !desktop_profile_matches(dev))
        return sysfs_emit(buff, "status=skipped reason=platform_mismatch\n");
    if (g_smu.mp1_firmware_version != 0x002b1900)
        return sysfs_emit(buff, "status=skipped reason=smu_firmware_mismatch firmware=0x%x\n",
                          g_smu.mp1_firmware_version);
    if (g_smu.pm_protocol_attempted)
        return sysfs_emit(buff, "status=skipped reason=already_attempted\n");
    if (!region || base < SZ_1M || g_smu.pm_dram_map_size != sizeof(scratch) || g_smu.pm_dram_map_size_alt)
        return sysfs_emit(buff, "status=skipped reason=baseline_mapping_unavailable\n");
    refusal = trace_pm_range(base, sizeof(scratch));
    if (refusal)
        return sysfs_emit(buff, "status=skipped reason=%s\n", refusal);
    pat = trace_pm_pte(region, base, "desktop_transfer_wb");
    if (pat != 6)
        return sysfs_emit(buff, "status=skipped reason=baseline_mapping_not_verified pat=%d\n", pat);
    if (pm_nonzero_bytes(region, scratch, sizeof(scratch)))
        return sysfs_emit(buff, "status=skipped reason=baseline_buffer_changed\n");

    /* Desktop Zen+ uses 0x0d for PM ID and 0x0a for transfer.
     * Keep the firmware-provided base intact and this sample out of pm_table.
     */
    g_smu.pm_protocol_attempted = true;
    smu_args_init(&args, 0);
    pm_id_reply = send_command(dev, 0x0d, &args, MAILBOX_TYPE_RSMU, true);
    pm_id = args.s.arg0;
    if (pm_id_reply == SMU_Return_CommandTimeout || pm_id_reply == SMU_Return_PCIFailed ||
        pm_id_reply == SMU_Return_CmdRejectedBusy)
        return sysfs_emit(buff, "status=skipped reason=pm_id_transport_failed pm_id_reply=0x%x pm_id_raw=0x%08x\n",
                          pm_id_reply, pm_id);
    if (pm_nonzero_bytes(region, scratch, sizeof(scratch)))
        return sysfs_emit(buff, "status=skipped reason=baseline_changed_after_pm_id pm_id_reply=0x%x pm_id_raw=0x%08x\n",
                          pm_id_reply, pm_id);

    frame = kmalloc(sizeof(scratch), GFP_KERNEL);
    if (!frame)
        return sysfs_emit(buff, "status=skipped reason=frame_allocation_failed pm_id_reply=0x%x pm_id_raw=0x%08x\n",
                          pm_id_reply, pm_id);
    smu_args_init(&args, 0);
    reply = send_command(dev, 0x0a, &args, MAILBOX_TYPE_RSMU, true);
    immediate = pm_nonzero_bytes(region, frame, sizeof(scratch));
    sample = "immediate";
    usleep_range(2000, 2500);
    after_2ms = pm_nonzero_bytes(region, scratch, sizeof(scratch));
    if (after_2ms) {
        sample = "after_2ms";
        memcpy(frame, scratch, sizeof(scratch));
    }
    usleep_range(18000, 20000);
    after_22ms = pm_nonzero_bytes(region, scratch, sizeof(scratch));
    if (after_22ms || (!immediate && !after_2ms)) {
        sample = "after_22ms";
        memcpy(frame, scratch, sizeof(scratch));
    }
    if (reply == SMU_Return_OK && !immediate && !after_2ms && !after_22ms) {
        mapping = trace_pm_mapping(scratch, sizeof(scratch), "desktop_mapping_comparison", frame);
        if (mapping.wb_after > 0)
            sample = "wb_after";
        else if (mapping.uc > 0)
            sample = "uc";
    }

    header = sysfs_emit(buff,
                        "status=sampled base=0x%llx bytes=%zu reply=0x%x pat=%d before=0 immediate=%d after_2ms=%d after_22ms=%d uc=%d wb_after=%d "
                        "pm_id_reply=0x%x pm_id_raw=0x%08x frame_sample=%s payload_hex=",
                        base, sizeof(scratch), reply, pat, immediate, after_2ms, after_22ms, mapping.uc, mapping.wb_after,
                        pm_id_reply, pm_id, sample);
    end = bin2hex(buff + header, frame, sizeof(scratch));
    kfree(frame);
    *end++ = '\n';
    *end = '\0';
    return end - buff;
}

ssize_t smu_lhm_pm_protocol_check(struct pci_dev *dev, char *buff)
{
    ssize_t size;

    mutex_lock(&lhm_pm_read_mutex);
    size = probe_desktop_pm_transfer(dev, buff);
    mutex_unlock(&lhm_pm_read_mutex);
    return size;
}

bool smu_lhm_pm_trace_enabled(void)
{
    return trace_pinnacle_pm();
}

bool smu_lhm_pm_live_enabled(void)
{
    return lhm_pm_live;
}

bool smu_lhm_pm_live_matches(struct pci_dev *dev)
{
    return !lhm_pm_trace && desktop_profile_matches(dev);
}

/* Return zero only after the ID and the firmware-owned buffer have been checked. */
static ssize_t prepare_live_desktop_pm(struct pci_dev *dev, char *buff)
{
    smu_req_args_t args;
    enum smu_return_val reply;
    const char *refusal;
    u64 base;
    u32 high;

    smu_args_init(&args, 1);
    reply = send_command(dev, 0x02, &args, MAILBOX_TYPE_MP1, true);
    if (reply != SMU_Return_OK || args.s.arg0 != 0x002b1900)
        return sysfs_emit(buff, "status=smu_firmware_unqualified reply=0x%x firmware=0x%08x\n", reply, args.s.arg0);

    smu_args_init(&args, 0);
    reply = send_command(dev, 0x0d, &args, MAILBOX_TYPE_RSMU, true);
    if (reply != SMU_Return_OK)
        return sysfs_emit(buff, "status=pm_id_read_failed reply=0x%x\n", reply);
    if (args.s.arg0 != LHM_PINNACLE_PM_ID)
        return sysfs_emit(buff, "status=unsupported_pm_id pm_id=0x%08x reply=0x%x\n", args.s.arg0, reply);

    smu_args_init(&args, 0);
    reply = send_command(dev, 0x0b, &args, MAILBOX_TYPE_RSMU, true);
    if (reply != SMU_Return_OK)
        return sysfs_emit(buff, "status=address_prepare_failed reply=0x%x\n", reply);
    high = args.s.arg0;
    smu_args_init(&args, 0);
    reply = send_command(dev, 0x0c, &args, MAILBOX_TYPE_RSMU, true);
    if (reply != SMU_Return_OK)
        return sysfs_emit(buff, "status=address_query_failed reply=0x%x\n", reply);
    base = args.s.arg0;
    if (high || args.s.arg1 || base < SZ_1M || base > U32_MAX - (LHM_PINNACLE_PM_BYTES - 1) ||
        !IS_ALIGNED(base, sizeof(u32)))
        return sysfs_emit(buff, "status=unqualified_smu_address base=0x%llx\n", base);
    refusal = trace_pm_range(base, LHM_PINNACLE_PM_BYTES);
    if (refusal)
        return sysfs_emit(buff, "status=%s base=0x%llx\n", refusal, base);

    smu_args_init(&args, 0);
    reply = send_command(dev, 0x0e, &args, MAILBOX_TYPE_RSMU, true);
    if (reply != SMU_Return_OK && reply != SMU_Return_UnknownCmd)
        return sysfs_emit(buff, "status=address_finalize_failed reply=0x%x\n", reply);

    g_smu.pm_table_virt_addr = ioremap_cache(base, LHM_PINNACLE_PM_BYTES);
    if (trace_pm_pte(g_smu.pm_table_virt_addr, base, "desktop_live_wb") != 6) {
        if (g_smu.pm_table_virt_addr)
            iounmap(g_smu.pm_table_virt_addr);
        g_smu.pm_table_virt_addr = NULL;
        return sysfs_emit(buff, "status=live_mapping_not_verified base=0x%llx\n", base);
    }
    g_smu.pm_dram_base = base;
    return 0;
}

static ssize_t live_desktop_pm(struct pci_dev *dev, char *buff)
{
    unsigned char frame[LHM_PINNACLE_PM_BYTES];
    smu_req_args_t args;
    enum smu_return_val reply;
    ssize_t size;
    char *end;

    BUILD_BUG_ON(2 * sizeof(frame) + 128 >= PAGE_SIZE);
    if (!g_smu.pm_table_virt_addr) {
        size = prepare_live_desktop_pm(dev, buff);
        if (size)
            return size;
    }
    smu_args_init(&args, 0);
    reply = send_command(dev, 0x0a, &args, MAILBOX_TYPE_RSMU, true);
    if (reply != SMU_Return_OK)
        return sysfs_emit(buff, "status=transfer_failed reply=0x%x pm_id=0x%08x\n", reply, LHM_PINNACLE_PM_ID);
    usleep_range(2000, 2500);
    memcpy_fromio(frame, g_smu.pm_table_virt_addr, sizeof(frame));
    size = sysfs_emit(buff, "status=read pm_id=0x%08x reply=0x%x base=0x%llx payload_hex=",
                      LHM_PINNACLE_PM_ID, reply, g_smu.pm_dram_base);
    end = bin2hex(buff + size, frame, sizeof(frame));
    *end++ = '\n';
    *end = '\0';
    return end - buff;
}

ssize_t smu_lhm_pm_live_frame(struct pci_dev *dev, char *buff)
{
    ssize_t size;

    mutex_lock(&lhm_pm_read_mutex);
    size = live_desktop_pm(dev, buff);
    mutex_unlock(&lhm_pm_read_mutex);
    return size;
}

void smu_lhm_pm_live_reset(void)
{
    mutex_lock(&lhm_pm_read_mutex);
    if (g_smu.pm_table_virt_addr)
        iounmap(g_smu.pm_table_virt_addr);
    g_smu.pm_table_virt_addr = NULL;
    g_smu.pm_dram_base = 0;
    mutex_unlock(&lhm_pm_read_mutex);
}
