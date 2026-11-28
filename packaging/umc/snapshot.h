/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LHM_UMC_SNAPSHOT_H
#define LHM_UMC_SNAPSHOT_H

/* The includer provides read_smn_word(); the module binds it to node 0. */
static const u32 umc_bases[] = { 0x050000, 0x150000 };
#define UMC_COUNT (sizeof(umc_bases) / sizeof(*umc_bases))
#define SDP_CTRL 0x104U
#define SDP_INIT (1U << 31)
#define CS_ENABLE 1U
#define TIMING_WORD 0x204U
#define TIMING_MASK 0x3f3f7f3fU
/* Keep the v2 prefix in the v3 register order. Research captures keep the raw words. */
static const u32 extra_offsets[] = { 0x208, 0x200, 0x12c, 0x260, 0x264, 0x20c, 0x210, 0x214, 0x230 };

struct channel_result {
	bool attempted;
	bool valid;
	int transport_rc;
	u32 raw;
	u32 cl;
	u32 tras;
	u32 trcdrd;
	u32 trcdwr;
	u32 extra[sizeof(extra_offsets) / sizeof(*extra_offsets)];
};

struct snapshot {
	u32 failed_address;
	struct channel_result channels[UMC_COUNT];
};

static int confirm_topology(struct snapshot *result)
{
	static const u32 cs_offsets[] = { 0x00, 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c };
	unsigned int channel, cs;
	u32 address, word, enabled;
	int rc;

	/* The reviewed stand profile has one populated DDR4 DIMM in each bank. */
	for (channel = 0; channel < UMC_COUNT; ++channel) {
		address = umc_bases[channel] + SDP_CTRL;
		word = 0;
		rc = read_smn_word(address, &word);
		if (rc || word == ~0U) {
			result->failed_address = address;
			return rc ? rc : -ENODATA;
		}
		if (!(word & SDP_INIT)) {
			result->failed_address = address;
			return -ENXIO;
		}

		enabled = 0;
		for (cs = 0; cs < sizeof(cs_offsets) / sizeof(*cs_offsets); ++cs) {
			address = umc_bases[channel] + cs_offsets[cs];
			word = 0;
			rc = read_smn_word(address, &word);
			if (rc || word == ~0U) {
				result->failed_address = address;
				return rc ? rc : -ENODATA;
			}
			enabled |= word & CS_ENABLE;
		}
		if (!enabled) {
			result->failed_address = umc_bases[channel] + cs_offsets[0];
			return -ENXIO;
		}
	}

	return 0;
}

#if !defined(LHM_UMC_RENOIR) && !defined(LHM_UMC_PINNACLE_RESEARCH)
static int decode_timing(struct channel_result *channel)
{
	u32 raw = channel->raw;

	/* Unknown bits are rejected conservatively; their meaning is undocumented. */
	if (raw == ~0U)
		return -ENODATA;
	if (raw & ~TIMING_MASK)
		return -EBADMSG;

	channel->cl = raw & 0x3fU;
	channel->tras = (raw >> 8) & 0x7fU;
	channel->trcdrd = (raw >> 16) & 0x3fU;
	channel->trcdwr = (raw >> 24) & 0x3fU;
	if (!channel->cl || !channel->tras || !channel->trcdrd || !channel->trcdwr)
		return -EBADMSG;

	channel->valid = true;
	return 0;
}
#endif

static int collect_snapshot(bool profile_matches, struct snapshot *result)
{
	unsigned int index, word;
	int rc;

	if (!profile_matches)
		return -ENODEV;

	rc = confirm_topology(result);
	if (rc)
		return rc;

	for (index = 0; index < UMC_COUNT; ++index) {
		struct channel_result *channel = &result->channels[index];
		u32 address = umc_bases[index] + TIMING_WORD;

		channel->attempted = true;
		channel->transport_rc = read_smn_word(address, &channel->raw);
		rc = channel->transport_rc;
#if defined(LHM_UMC_RENOIR) || defined(LHM_UMC_PINNACLE_RESEARCH)
		/* Preserve raw words without applying the Vermeer validity mask. */
		channel->valid = !rc && channel->raw != ~0U;
		if (!rc && !channel->valid)
			rc = -ENODATA;
#else
		if (!rc)
			rc = decode_timing(channel);
#endif
		if (rc) {
			result->failed_address = address;
			return rc;
		}
		for (word = 0; word < sizeof(extra_offsets) / sizeof(*extra_offsets); ++word) {
			address = umc_bases[index] + extra_offsets[word];
			rc = read_smn_word(address, &channel->extra[word]);
			if (rc || channel->extra[word] == ~0U) {
				result->failed_address = address;
				return rc ? rc : -ENODATA;
			}
		}
	}

	return 0;
}

#endif
