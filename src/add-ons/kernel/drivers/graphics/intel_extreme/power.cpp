/*
 * Copyright 2012-2013, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *	Alexander von Gluck IV, kallisti5@unixzen.com
 */


#include "power.h"


#undef TRACE
#define TRACE_POWER
#ifdef TRACE_POWER
#	define TRACE(x...) dprintf("intel_extreme:" x)
#else
#	define TRACE(x...)
#endif

#define ERROR(x...) dprintf("intel_extreme: " x)
#define CALLED(x...) TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


status_t
intel_en_gating(intel_info &info)
{
	CALLED();
	// Fix some problems on certain chips (taken from X driver)
	// TODO: clean this up
	if (info.pci->device_id == 0x2a02 || info.pci->device_id == 0x2a12) {
		TRACE("i965GM/i965GME quirk\n");
		write32(info, 0x6204, (1L << 29));
	} else if (info.device_type.InGroup(INTEL_GROUP_SNB)) {
		TRACE("SandyBridge clock gating\n");
		write32(info, 0x42020, (1L << 28) | (1L << 7) | (1L << 5));
	} else if (info.device_type.InGroup(INTEL_GROUP_IVB)) {
		TRACE("IvyBridge clock gating\n");
		write32(info, 0x42020, (1L << 28));
	} else if (info.device_type.InGroup(INTEL_GROUP_VLV)) {
		TRACE("ValleyView clock gating\n");
		write32(info, VLV_DISPLAY_BASE + 0x6200, (1L << 28));
	} else if (info.device_type.InGroup(INTEL_GROUP_ILK)) {
		TRACE("IronLake clock gating\n");
		write32(info, 0x42020, (1L << 7) | (1L << 5));
	} else if (info.device_type.InGroup(INTEL_GROUP_G4x)) {
		TRACE("G4x clock gating\n");
		write32(info, 0x6204, 0);
		write32(info, 0x6208, (1L << 9) | (1L << 7) | (1L << 6));
		write32(info, 0x6210, 0);

		uint32 gateValue = (1L << 28) | (1L << 3) | (1L << 2);
		if ((info.device_type.type & INTEL_TYPE_MOBILE) == INTEL_TYPE_MOBILE) {
			TRACE("G4x mobile clock gating\n");
			gateValue |= 1L << 18;
		}
		write32(info, 0x6200, gateValue);
	} else {
		TRACE("i965 quirk\n");
		write32(info, 0x6204, (1L << 29) | (1L << 23));
	}
	write32(info, 0x7408, 0x10);

	return B_OK;
}


static bool
gen9_forcewake(intel_info &info, bool wake)
{
	static const uint32 kDomains[][2] = {
		{ GEN9_FORCEWAKE_RENDER, GEN9_FORCEWAKE_ACK_RENDER },
		{ GEN9_FORCEWAKE_MEDIA, GEN9_FORCEWAKE_ACK_MEDIA },
		{ GEN9_FORCEWAKE_BLITTER, GEN9_FORCEWAKE_ACK_BLITTER },
	};

	bool ok = true;
	for (size_t i = 0; i < B_COUNT_OF(kDomains); i++) {
		write32(info, kDomains[i][0], wake
			? INTEL_MASKED_BIT_ENABLE(GEN9_FORCEWAKE_KERNEL)
			: INTEL_MASKED_BIT_DISABLE(GEN9_FORCEWAKE_KERNEL));
		if (!wake)
			continue;

		bigtime_t timeout = system_time() + 50000;
		while ((read32(info, kDomains[i][1]) & GEN9_FORCEWAKE_KERNEL) == 0) {
			if (system_time() > timeout) {
				ERROR("%s: forcewake 0x%" B_PRIx32 " not acknowledged\n",
					__func__, kDomains[i][0]);
				ok = false;
				break;
			}
			spin(10);
		}
	}
	return ok;
}


static timer sRC6CheckTimer;
static intel_info* sRC6CheckInfo;
static uint32 sRC6StartResidency;
static bigtime_t sRC6StartTime;


static int32
gen9_rc6_check(timer* /*timer*/)
{
	// The counter runs in units of 1.28 us and is not reset by a warm
	// reboot, so only the difference since enabling means anything. It
	// wraps after about 91 minutes, which unsigned subtraction handles.
	uint32 residency = read32(*sRC6CheckInfo, INTEL6_GT_GFX_RC6)
		- sRC6StartResidency;
	uint32 residencyMs = (uint32)((uint64)residency * 128 / 100000);
	uint32 elapsedMs = (uint32)((system_time() - sRC6StartTime) / 1000);
	uint32 rcState = read32(*sRC6CheckInfo, INTEL6_GT_CORE_STATUS)
		& INTEL6_RCn_MASK;
	dprintf("intel_extreme: RC6 residency %" B_PRIu32 " of %" B_PRIu32
		" ms (%" B_PRIu32 "%%), GT now in %s\n", residencyMs, elapsedMs,
		elapsedMs > 0 ? residencyMs * 100 / elapsedMs : 0,
		rcState == INTEL6_RC6 ? "RC6" : rcState == INTEL6_RC0 ? "RC0"
			: "another RC state");
	return B_HANDLED_INTERRUPT;
}


static status_t
gen9_enable_rc6(intel_info &info)
{
	ERROR("%s: Enabling Gen9 RC6 render standby\n", __func__);

	if (!gen9_forcewake(info, true)) {
		gen9_forcewake(info, false);
		return B_ERROR;
	}

	write32(info, INTEL6_RC_CONTROL, 0);
	write32(info, INTEL6_RC_STATE, 0);

	write32(info, INTEL6_RC6_WAKE_RATE_LIMIT, 54 << 16);
	write32(info, INTEL6_RC_EVALUATION_INTERVAL, 125000);	// 125000 * 1.28 us
	write32(info, INTEL6_RC_IDLE_HYSTERSIS, 25);

	static const uint32 kRings[] = { GEN9_RENDER_RING_BASE,
		GEN9_BSD_RING_BASE, GEN9_VEBOX_RING_BASE, GEN9_BLT_RING_BASE };
	for (size_t i = 0; i < B_COUNT_OF(kRings); i++)
		write32(info, GEN9_RING_MAX_IDLE(kRings[i]), 10);

	write32(info, INTEL6_RC_SLEEP, 0);

	// coarse power gating of the render and media wells
	write32(info, GEN9_MEDIA_PG_IDLE_HYSTERESIS, 250);
	write32(info, GEN9_RENDER_PG_IDLE_HYSTERESIS, 250);

	write32(info, INTEL6_RC6_THRESHOLD, 37500);	// 37.5 of 125 ms per interval

	// WaRsDisableCoarsePowerGating: Skylake GT3/GT4 hang with power gating
	// next to RC6; leave it off on all Skylake to be safe.
	if (!info.device_type.InGroup(INTEL_GROUP_SKY)) {
		write32(info, GEN9_PG_ENABLE,
			GEN9_RENDER_PG_ENABLE | GEN9_MEDIA_PG_ENABLE);
	}

	write32(info, INTEL6_RC_CONTROL, INTEL6_RC_CTL_HW_ENABLE
		| INTEL6_RC_CTL_RC6_ENABLE | INTEL6_RC_CTL_EI_MODE(1));

	gen9_forcewake(info, false);

	if (sRC6CheckInfo == NULL) {
		sRC6CheckInfo = &info;
		sRC6StartResidency = read32(info, INTEL6_GT_GFX_RC6);
		sRC6StartTime = system_time();
		add_timer(&sRC6CheckTimer, gen9_rc6_check, 10000000,
			B_ONE_SHOT_RELATIVE_TIMER);
	}

	return B_OK;
}


status_t
intel_en_downclock(intel_info &info)
{
	CALLED();

	if (info.device_type.Generation() == 9
		&& info.device_type.InFamily(INTEL_FAMILY_LAKE)) {
		return gen9_enable_rc6(info);
	}

	if (!info.device_type.InGroup(INTEL_GROUP_SNB)
		&& !info.device_type.InGroup(INTEL_GROUP_IVB)) {
		TRACE("%s: Downclocking not supported on this chipset.\n", __func__);
		return B_NOT_ALLOWED;
	}

	if((info.device_type.type & INTEL_TYPE_MOBILE) == 0) {
		// I don't see a point enabling auto-downclocking on non-mobile devices.
		TRACE("%s: Skip GPU downclocking on non-mobile device.\n", __func__);
		return B_NOT_ALLOWED;
	}
	// TODO: Check for deep RC6
	// IvyBridge, SandyBridge, and Haswell can do depth 1 atm
	// Some chipsets can go deeper... but this is safe for now
	// Haswell should *NOT* do over depth 1;
	int depth = 1;

	// Lets always print this for now incase it causes regressions for someone.
	ERROR("%s: Enabling Intel GPU auto downclocking depth %d\n", __func__,
		depth);

	/* Magical sequence of register writes to enable
	 * downclocking from the fine folks at Xorg
	 */
	write32(info, INTEL6_RC_STATE, 0);

	uint32 rpStateCapacity = read32(info, INTEL6_RP_STATE_CAP);
	uint32 gtPerfStatus = read32(info, INTEL6_GT_PERF_STATUS);
	uint8 maxDelay = rpStateCapacity & 0xff;
	uint8 minDelay = (rpStateCapacity & 0xff0000) >> 16;

	write32(info, INTEL6_RC_CONTROL, 0);

	write32(info, INTEL6_RC1_WAKE_RATE_LIMIT, 1000 << 16);
	write32(info, INTEL6_RC6_WAKE_RATE_LIMIT, 40 << 16 | 30);
	write32(info, INTEL6_RC6pp_WAKE_RATE_LIMIT, 30);
	write32(info, INTEL6_RC_EVALUATION_INTERVAL, 125000);
	write32(info, INTEL6_RC_IDLE_HYSTERSIS, 25);

	// TODO: Idle each ring

	write32(info, INTEL6_RC_SLEEP, 0);
	write32(info, INTEL6_RC1e_THRESHOLD, 1000);
	write32(info, INTEL6_RC6_THRESHOLD, 50000);
	write32(info, INTEL6_RC6p_THRESHOLD, 100000);
	write32(info, INTEL6_RC6pp_THRESHOLD, 64000);

	uint32 rc6Mask = INTEL6_RC_CTL_RC6_ENABLE;

	if (depth > 1)
		rc6Mask |= INTEL6_RC_CTL_RC6p_ENABLE;
	if (depth > 2)
		rc6Mask |= INTEL6_RC_CTL_RC6pp_ENABLE;

	write32(info, INTEL6_RC_CONTROL, rc6Mask | INTEL6_RC_CTL_EI_MODE(1)
		| INTEL6_RC_CTL_HW_ENABLE);
	write32(info, INTEL6_RPNSWREQ, INTEL6_FREQUENCY(10) | INTEL6_OFFSET(0)
		| INTEL6_AGGRESSIVE_TURBO);
	write32(info, INTEL6_RC_VIDEO_FREQ, INTEL6_FREQUENCY(12));

	write32(info, INTEL6_RP_DOWN_TIMEOUT, 1000000);
	write32(info, INTEL6_RP_INTERRUPT_LIMITS, maxDelay << 24 | minDelay << 16);

	write32(info, INTEL6_RP_UP_THRESHOLD, 59400);
	write32(info, INTEL6_RP_DOWN_THRESHOLD, 245000);
	write32(info, INTEL6_RP_UP_EI, 66000);
	write32(info, INTEL6_RP_DOWN_EI, 350000);

	write32(info, INTEL6_RP_IDLE_HYSTERSIS, 10);
	write32(info, INTEL6_RP_CONTROL, INTEL6_RP_MEDIA_TURBO
		| INTEL6_RP_MEDIA_HW_NORMAL_MODE | INTEL6_RP_MEDIA_IS_GFX
		| INTEL6_RP_ENABLE | INTEL6_RP_UP_BUSY_AVG
		| INTEL6_RP_DOWN_IDLE_CONT);
		// TODO: | (HASWELL ? GEN7_RP_DOWN_IDLE_AVG : INTEL6_RP_DOWN_IDLE_CONT));

	// TODO: wait for (read32(INTEL6_PCODE_MAILBOX) & INTEL6_PCODE_READY)
	write32(info, INTEL6_PCODE_DATA, 0);
	write32(info, INTEL6_PCODE_MAILBOX, INTEL6_PCODE_READY
		| INTEL6_PCODE_WRITE_MIN_FREQ_TABLE);
	// TODO: wait for (read32(INTEL6_PCODE_MAILBOX) & INTEL6_PCODE_READY)

	// TODO: check for overclock support and set.

	// Calculate limits and enforce them
	uint8 gtPerfShift = (gtPerfStatus & 0xff00) >> 8;
	if (gtPerfShift >= maxDelay)
		gtPerfShift = maxDelay;
	uint32 limits = maxDelay << 24;
	if (gtPerfShift <= minDelay) {
		gtPerfShift = minDelay;
		limits |= minDelay << 16;
	}
	write32(info, INTEL6_RP_INTERRUPT_LIMITS, limits);

	write32(info, INTEL6_RPNSWREQ, INTEL6_FREQUENCY(gtPerfShift)
		| INTEL6_OFFSET(0) | INTEL6_AGGRESSIVE_TURBO);

	// Requires MSI to be enabled.
	write32(info, INTEL6_PMIER, INTEL6_PM_DEFERRED_EVENTS);
	// TODO: Review need for spin lock irq rps here?
	write32(info, INTEL6_PMIMR, 0);
	// TODO: Review need for spin unlock irq rps here?
	write32(info, INTEL6_PMINTRMSK, 0);

	return B_OK;
}


void
intel_power_uninit(intel_info &info)
{
	if (sRC6CheckInfo == &info) {
		cancel_timer(&sRC6CheckTimer);
		sRC6CheckInfo = NULL;
	}
}
