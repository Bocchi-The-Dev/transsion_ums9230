/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PulseCore core (v1.5.0): /sys/kernel/pulsecore/ registry, live 6-profile
 * state machine (balanced, battery, smooth, bypass, gaming, ultra), SleepPulse
 * display state, GamePulse auto-gaming overlay, unified HW bypass charging,
 * CASS steering helpers, PulseGov & PulseGPU parameter sync, late_initcall
 * safe activation, Mali AXI QoS DT fixup, and unified single-syscall telemetry.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/ratelimit.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include "pulsecore_internal.h"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("PulseCore");
MODULE_DESCRIPTION("PulseCore kernel QoL, governor & stability engine (v" PULSECORE_VERSION ")");

#define PC_ROOT_NAME	"pulsecore"

struct kobject *pc_root_kobj;
/* Stay dormant during early boot until late_initcall finishes all subsystem init. */
static atomic_t pc_state_enabled = ATOMIC_INIT(0);
static atomic_t pc_state_profile = ATOMIC_INIT(PC_PROFILE_SMOOTH);
static atomic_t pc_state_prof_gen = ATOMIC_INIT(1);
static bool pc_low_ram_flag __read_mostly;

/* SleepPulse display power state (1 = screen on, 0 = screen off). */
static atomic_t pc_screen_on = ATOMIC_INIT(1);
static ATOMIC_NOTIFIER_HEAD(pc_screen_notifier_list);

/* GamePulse automatic non-destructive gaming overlay state. */
static atomic_t pc_auto_game_mode = ATOMIC_INIT(1);
static atomic_t pc_game_active = ATOMIC_INIT(0);
static DEFINE_SPINLOCK(pc_game_lock);
static bool pc_game_3d_armed;
static bool pc_game_feas_armed;
static bool pc_game_quiet_armed;
static unsigned long pc_game_3d_since;
static unsigned long pc_game_feas_since;
static unsigned long pc_game_quiet_since;

bool pc_is_low_ram(void)
{
	return pc_low_ram_flag;
}

/* Hardware Bypass Charging (Charge Separation) state */
static DEFINE_MUTEX(pc_bypass_lock);
static atomic_t pc_bypass_charging = ATOMIC_INIT(0);
static atomic_t pc_bypass_want = ATOMIC_INIT(0);
static pulsecore_bypass_cb_t pc_bypass_cb;
static void *pc_bypass_data;

const struct pc_profile_data pc_profiles[PC_PROFILE_MAX] = {
	[PC_PROFILE_BALANCED] = {
		.tf_max_current_ua	= 2000000,
		.tf_throttle_current_ua	= 1100000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= false,
		.tf_hw_bypass		= false,
		.mp_swappiness_bias	= 0,
		.mp_mglru_min_ttl_ms	= 0,
		.mp_touch_ttl_boost_ms	= 0,
		.mp_fg_chain_depth	= 3,
		.mp_fg_swap_cluster	= 2,
		.ms_penalty_scale	= 1024,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 85,
		.fp_scroll_boost_ms	= 110,
		.fp_launch_boost_ms	= 450,
		.fp_util_clamp_min	= 256,
		.fp_launch_util_min	= 460,
		.fp_launch_cass_uclamp	= 580,
		.fp_fg_cass_uclamp	= 0,
		.fp_devfreq_floor_pct	= 30,
		.fp_idle_latency_cap_us	= 300,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 150,
		.io_bg_ra_cap_pct	= 60,
		.bp_boost_ms		= 25,
		.bp_util_floor		= 224,
		.bp_cass_uclamp_min	= 320,
		.pgov = {
			.up_rate_limit_us	= 1000,
			.down_rate_limit_us	= 8000,
			.big_margin		= 22,
			.little_margin		= 15,
			.slope_gain		= 96,
			.big_knee_pct		= 75,
			.fg_floor_util		= 0,
		},
		.pgpu = {
			.upthreshold		= 80,
			.downdiff		= 12,
			.slope_gain		= 88,
			.hold_ms		= 35,
			.floor_pct		= 30,
		},
	},
	[PC_PROFILE_BATTERY] = {
		.tf_max_current_ua	= 1500000,
		.tf_throttle_current_ua	= 850000,
		.tf_bypass_current_ua	= 1500000,
		.tf_charge_cap		= true,
		.tf_hw_bypass		= false,
		.mp_swappiness_bias	= -20,
		.mp_mglru_min_ttl_ms	= 0,
		.mp_touch_ttl_boost_ms	= 0,
		.mp_fg_chain_depth	= 2,
		.mp_fg_swap_cluster	= 1,
		.ms_penalty_scale	= 1280,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 45,
		.fp_scroll_boost_ms	= 60,
		.fp_launch_boost_ms	= 250,
		.fp_util_clamp_min	= 128,
		.fp_launch_util_min	= 280,
		.fp_launch_cass_uclamp	= 0,
		.fp_fg_cass_uclamp	= 0,
		.fp_devfreq_floor_pct	= 15,
		.fp_idle_latency_cap_us	= 0,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 125,
		.io_bg_ra_cap_pct	= 50,
		.bp_boost_ms		= 15,
		.bp_util_floor		= 160,
		.bp_cass_uclamp_min	= 0,
		.pgov = {
			.up_rate_limit_us	= 2000,
			.down_rate_limit_us	= 4000,
			.big_margin		= 12,
			.little_margin		= 8,
			.slope_gain		= 0,
			.big_knee_pct		= 85,
			.fg_floor_util		= 0,
		},
		.pgpu = {
			.upthreshold		= 88,
			.downdiff		= 8,
			.slope_gain		= 0,
			.hold_ms		= 15,
			.floor_pct		= 15,
		},
	},
	[PC_PROFILE_SMOOTH] = {
		.tf_max_current_ua	= 1900000,
		.tf_throttle_current_ua	= 1050000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= false,
		.tf_hw_bypass		= false,
		.mp_swappiness_bias	= 0,
		.mp_mglru_min_ttl_ms	= 0,
		.mp_touch_ttl_boost_ms	= 0,
		.mp_fg_chain_depth	= 3,
		.mp_fg_swap_cluster	= 2,
		.ms_penalty_scale	= 1280,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 125,
		.fp_scroll_boost_ms	= 160,
		.fp_launch_boost_ms	= 600,
		.fp_util_clamp_min	= 384,
		.fp_launch_util_min	= 600,
		.fp_launch_cass_uclamp	= 640,
		.fp_fg_cass_uclamp	= 320,
		.fp_devfreq_floor_pct	= 45,
		.fp_idle_latency_cap_us	= 120,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 200,
		.io_bg_ra_cap_pct	= 45,
		.bp_boost_ms		= 35,
		.bp_util_floor		= 320,
		.bp_cass_uclamp_min	= 384,
		.pgov = {
			.up_rate_limit_us	= 250,
			.down_rate_limit_us	= 14000,
			.big_margin		= 28,
			.little_margin		= 18,
			.slope_gain		= 128,
			.big_knee_pct		= 68,
			.fg_floor_util		= 160,
		},
		.pgpu = {
			.upthreshold		= 70,
			.downdiff		= 15,
			.slope_gain		= 128,
			.hold_ms		= 55,
			.floor_pct		= 45,
		},
	},
	[PC_PROFILE_BYPASS] = {
		.tf_max_current_ua	= 2000000,
		.tf_throttle_current_ua	= 1000000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= true,
		.tf_hw_bypass		= true,
		.mp_swappiness_bias	= 0,
		.mp_mglru_min_ttl_ms	= 0,
		.mp_touch_ttl_boost_ms	= 0,
		.mp_fg_chain_depth	= 3,
		.mp_fg_swap_cluster	= 2,
		.ms_penalty_scale	= 1152,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 110,
		.fp_scroll_boost_ms	= 140,
		.fp_launch_boost_ms	= 500,
		.fp_util_clamp_min	= 320,
		.fp_launch_util_min	= 540,
		.fp_launch_cass_uclamp	= 600,
		.fp_fg_cass_uclamp	= 256,
		.fp_devfreq_floor_pct	= 40,
		.fp_idle_latency_cap_us	= 200,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 175,
		.io_bg_ra_cap_pct	= 50,
		.bp_boost_ms		= 30,
		.bp_util_floor		= 288,
		.bp_cass_uclamp_min	= 352,
		.pgov = {
			.up_rate_limit_us	= 500,
			.down_rate_limit_us	= 12000,
			.big_margin		= 25,
			.little_margin		= 16,
			.slope_gain		= 104,
			.big_knee_pct		= 72,
			.fg_floor_util		= 96,
		},
		.pgpu = {
			.upthreshold		= 76,
			.downdiff		= 14,
			.slope_gain		= 104,
			.hold_ms		= 45,
			.floor_pct		= 40,
		},
	},
	[PC_PROFILE_GAMING] = {
		.tf_max_current_ua	= 1800000,
		.tf_throttle_current_ua	= 900000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= true,
		.tf_hw_bypass		= true,
		.mp_swappiness_bias	= -20,
		.mp_mglru_min_ttl_ms	= 0,
		.mp_touch_ttl_boost_ms	= 0,
		.mp_fg_chain_depth	= 1,
		.mp_fg_swap_cluster	= 3,
		.ms_penalty_scale	= 1408,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 140,
		.fp_scroll_boost_ms	= 170,
		.fp_launch_boost_ms	= 650,
		.fp_util_clamp_min	= 448,
		.fp_launch_util_min	= 680,
		.fp_launch_cass_uclamp	= 700,
		.fp_fg_cass_uclamp	= 384,
		.fp_devfreq_floor_pct	= 55,
		.fp_idle_latency_cap_us	= 80,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 200,
		.io_bg_ra_cap_pct	= 35,
		.bp_boost_ms		= 40,
		.bp_util_floor		= 384,
		.bp_cass_uclamp_min	= 416,
		.pgov = {
			.up_rate_limit_us	= 0,
			.down_rate_limit_us	= 20000,
			.big_margin		= 28,
			.little_margin		= 20,
			.slope_gain		= 152,
			.big_knee_pct		= 68,
			.fg_floor_util		= 256,
		},
		.pgpu = {
			.upthreshold		= 60,
			.downdiff		= 18,
			.slope_gain		= 152,
			.hold_ms		= 80,
			.floor_pct		= 55,
		},
	},
	[PC_PROFILE_ULTRA] = {
		.tf_max_current_ua	= 1800000,
		.tf_throttle_current_ua	= 900000,
		.tf_bypass_current_ua	= 2000000,
		.tf_charge_cap		= true,
		.tf_hw_bypass		= true,
		.mp_swappiness_bias	= -25,
		.mp_mglru_min_ttl_ms	= 0,
		.mp_touch_ttl_boost_ms	= 0,
		.mp_fg_chain_depth	= 1,
		.mp_fg_swap_cluster	= 3,
		.ms_penalty_scale	= 1536,
		.ms_protect_fg_preempt	= true,
		.ms_bg_little_contain	= true,
		.fp_input_boost_ms	= 150,
		.fp_scroll_boost_ms	= 185,
		.fp_launch_boost_ms	= 750,
		.fp_util_clamp_min	= 512,
		.fp_launch_util_min	= 768,
		.fp_launch_cass_uclamp	= 768,
		.fp_fg_cass_uclamp	= 420,
		.fp_devfreq_floor_pct	= 65,
		.fp_idle_latency_cap_us	= 50,
		.fp_thermal_derate	= true,
		.io_fg_ra_boost_pct	= 225,
		.io_bg_ra_cap_pct	= 25,
		.bp_boost_ms		= 45,
		.bp_util_floor		= 448,
		.bp_cass_uclamp_min	= 448,
		.pgov = {
			.up_rate_limit_us	= 0,
			.down_rate_limit_us	= 24000,
			.big_margin		= 32,
			.little_margin		= 24,
			.slope_gain		= 176,
			.big_knee_pct		= 64,
			.fg_floor_util		= 320,
		},
		.pgpu = {
			.upthreshold		= 55,
			.downdiff		= 20,
			.slope_gain		= 176,
			.hold_ms		= 100,
			.floor_pct		= 65,
		},
	},
};

static const char * const pc_profile_names[PC_PROFILE_MAX] = {
	"balanced", "battery", "smooth", "bypass", "gaming", "ultra",
};

struct pc_subsys_node pc_subsystems[PC_SUBSYS_MAX] = {
	[PC_SUBSYS_THERMFLOW]	= { .name = "thermflow" },
	[PC_SUBSYS_MEMPULSE]	= { .name = "mempulse" },
	[PC_SUBSYS_MEMSCHED]	= { .name = "sched" },
	[PC_SUBSYS_FRAMEPULSE]	= { .name = "framepulse" },
	[PC_SUBSYS_IOFLOW]	= { .name = "ioflow" },
	[PC_SUBSYS_BINDERPULSE]	= { .name = "binder" },
	[PC_SUBSYS_PULSEGUARD]	= { .name = "guard" },
};

void pc_static_kobj_release(struct kobject *kobj)
{
	/* Statically allocated inside pc_subsystems[]; nothing to free. */
}

bool pc_running(void)
{
	return atomic_read(&pc_state_enabled) != 0;
}

bool pulsecore_enabled(void)
{
	return pc_running();
}
EXPORT_SYMBOL_GPL(pulsecore_enabled);

enum pulsecore_profile pulsecore_profile(void)
{
	return (enum pulsecore_profile)atomic_read(&pc_state_profile);
}
EXPORT_SYMBOL_GPL(pulsecore_profile);

const char *pulsecore_profile_name(enum pulsecore_profile p)
{
	if (p < 0 || p >= PC_PROFILE_MAX)
		return "invalid";
	return pc_profile_names[p];
}
EXPORT_SYMBOL_GPL(pulsecore_profile_name);

void pulsecore_get_gov_params(struct pulsecore_gov_params *out)
{
	enum pulsecore_profile p = pulsecore_profile();

	if (!out)
		return;
	if (p < 0 || p >= PC_PROFILE_MAX)
		p = PC_PROFILE_SMOOTH;
	if (pulsecore_game_is_active() &&
	    p != PC_PROFILE_BATTERY &&
	    p != PC_PROFILE_GAMING &&
	    p != PC_PROFILE_ULTRA)
		p = PC_PROFILE_GAMING;
	*out = pc_profiles[p].pgov;
}
EXPORT_SYMBOL_GPL(pulsecore_get_gov_params);

void pulsecore_get_gpu_params(struct pulsecore_gpu_params *out)
{
	enum pulsecore_profile p = pulsecore_profile();

	if (!out)
		return;
	if (p < 0 || p >= PC_PROFILE_MAX)
		p = PC_PROFILE_SMOOTH;
	if (pulsecore_game_is_active() &&
	    p != PC_PROFILE_BATTERY &&
	    p != PC_PROFILE_GAMING &&
	    p != PC_PROFILE_ULTRA)
		p = PC_PROFILE_GAMING;
	*out = pc_profiles[p].pgpu;
}
EXPORT_SYMBOL_GPL(pulsecore_get_gpu_params);

unsigned int pulsecore_profile_gen(void)
{
	return (unsigned int)atomic_read(&pc_state_prof_gen);
}
EXPORT_SYMBOL_GPL(pulsecore_profile_gen);

static void pc_game_force_exit(bool bump_gen)
{
	unsigned long flags;
	bool was_active;

	spin_lock_irqsave(&pc_game_lock, flags);
	pc_game_3d_armed = false;
	pc_game_feas_armed = false;
	pc_game_quiet_armed = false;
	was_active = atomic_xchg(&pc_game_active, 0) != 0;
	if (was_active && bump_gen) {
		smp_wmb();
		atomic_inc(&pc_state_prof_gen);
	}
	spin_unlock_irqrestore(&pc_game_lock, flags);
}

bool pulsecore_screen_is_on(void)
{
	return atomic_read(&pc_screen_on) != 0;
}
EXPORT_SYMBOL_GPL(pulsecore_screen_is_on);

void pulsecore_set_screen_state(bool on)
{
	int want = on ? 1 : 0;

	if (atomic_xchg(&pc_screen_on, want) == want)
		return;

	if (!on)
		pc_game_force_exit(true);

	pulsecore_framepulse_on_screen_state(on);
	pulsecore_thermflow_on_screen_state(on);
	atomic_notifier_call_chain(&pc_screen_notifier_list,
				   on ? 1UL : 0UL, NULL);
}
EXPORT_SYMBOL_GPL(pulsecore_set_screen_state);

int pulsecore_register_screen_notifier(struct notifier_block *nb)
{
	if (!nb)
		return -EINVAL;
	return atomic_notifier_chain_register(&pc_screen_notifier_list, nb);
}
EXPORT_SYMBOL_GPL(pulsecore_register_screen_notifier);

int pulsecore_unregister_screen_notifier(struct notifier_block *nb)
{
	if (!nb)
		return -EINVAL;
	return atomic_notifier_chain_unregister(&pc_screen_notifier_list, nb);
}
EXPORT_SYMBOL_GPL(pulsecore_unregister_screen_notifier);

bool pulsecore_game_is_active(void)
{
	return pc_running() && atomic_read(&pc_game_active) != 0;
}
EXPORT_SYMBOL_GPL(pulsecore_game_is_active);

void pulsecore_game_note_sample(unsigned int gpu_load_pct,
				unsigned int feas_pressure,
				bool has_3d_thread)
{
	enum pulsecore_profile prof = pulsecore_profile();
	bool eligible = pc_running() &&
			atomic_read(&pc_auto_game_mode) != 0 &&
			pulsecore_screen_is_on() &&
			prof != PC_PROFILE_BATTERY &&
			prof != PC_PROFILE_GAMING &&
			prof != PC_PROFILE_ULTRA;
	unsigned long now = jiffies;
	unsigned long flags;
	bool changed = false;
	bool entered = false;

	if (!eligible) {
		pc_game_force_exit(true);
		return;
	}

	spin_lock_irqsave(&pc_game_lock, flags);
	if (!atomic_read(&pc_game_active)) {
		bool cond_3d = has_3d_thread && gpu_load_pct >= 35U;
		bool cond_feas = feas_pressure >= 96U;
		bool enter = false;

		if (cond_3d) {
			if (!pc_game_3d_armed) {
				pc_game_3d_since = now;
				pc_game_3d_armed = true;
			} else if (time_after_eq(now, pc_game_3d_since +
						 msecs_to_jiffies(1000))) {
				enter = true;
			}
		} else {
			pc_game_3d_armed = false;
		}

		if (cond_feas) {
			if (!pc_game_feas_armed) {
				pc_game_feas_since = now;
				pc_game_feas_armed = true;
			} else if (time_after_eq(now, pc_game_feas_since +
						 msecs_to_jiffies(1500))) {
				enter = true;
			}
		} else {
			pc_game_feas_armed = false;
		}

		if (enter) {
			atomic_set(&pc_game_active, 1);
			pc_game_3d_armed = false;
			pc_game_feas_armed = false;
			pc_game_quiet_armed = false;
			smp_wmb();
			atomic_inc(&pc_state_prof_gen);
			changed = true;
			entered = true;
		}
	} else {
		bool quiet = (gpu_load_pct < 20U && feas_pressure < 48U);

		if (quiet) {
			if (!pc_game_quiet_armed) {
				pc_game_quiet_since = now;
				pc_game_quiet_armed = true;
			} else if (time_after_eq(now, pc_game_quiet_since +
						 msecs_to_jiffies(5000))) {
				atomic_set(&pc_game_active, 0);
				pc_game_quiet_armed = false;
				smp_wmb();
				atomic_inc(&pc_state_prof_gen);
				changed = true;
				entered = false;
			}
		} else {
			pc_game_quiet_armed = false;
		}
	}
	spin_unlock_irqrestore(&pc_game_lock, flags);

	if (changed)
		pr_info("GamePulse %s (load=%u%% feas=%u 3d=%d)\n",
			entered ? "active" : "inactive",
			gpu_load_pct, feas_pressure, has_3d_thread ? 1 : 0);
}
EXPORT_SYMBOL_GPL(pulsecore_game_note_sample);

static void pc_bypass_work_fn(struct work_struct *work)
{
	int want, cur, ret = 0;

	mutex_lock(&pc_bypass_lock);
	want = atomic_read(&pc_bypass_want);
	cur = atomic_read(&pc_bypass_charging);
	if (want != cur) {
		if (pc_bypass_cb) {
			atomic_set(&pc_bypass_charging, want);
			ret = pc_bypass_cb(pc_bypass_data, want != 0);
			if (ret) {
				atomic_set(&pc_bypass_charging, cur);
				pr_warn_ratelimited("hw bypass sync(%d) failed: %d\n",
						    want, ret);
			}
		} else {
			atomic_set(&pc_bypass_charging, want);
		}
	}
	mutex_unlock(&pc_bypass_lock);
}
static DECLARE_WORK(pc_bypass_work, pc_bypass_work_fn);

void pulsecore_hw_bypass_sync(bool enable)
{
	int want = enable ? 1 : 0;

	if (atomic_xchg(&pc_bypass_want, want) == want &&
	    atomic_read(&pc_bypass_charging) == want)
		return;

	queue_work(system_power_efficient_wq, &pc_bypass_work);
}

int pulsecore_register_bypass_charging_cb(pulsecore_bypass_cb_t cb, void *data)
{
	int ret = 0;

	if (!cb)
		return -EINVAL;
	mutex_lock(&pc_bypass_lock);
	pc_bypass_cb = cb;
	pc_bypass_data = data;
	if (atomic_read(&pc_bypass_want)) {
		atomic_set(&pc_bypass_charging, 1);
		ret = cb(data, true);
		if (ret)
			atomic_set(&pc_bypass_charging, 0);
	}
	mutex_unlock(&pc_bypass_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(pulsecore_register_bypass_charging_cb);

void pulsecore_unregister_bypass_charging_cb(void *data)
{
	mutex_lock(&pc_bypass_lock);
	if (pc_bypass_data == data) {
		pc_bypass_cb = NULL;
		pc_bypass_data = NULL;
	}
	mutex_unlock(&pc_bypass_lock);
}
EXPORT_SYMBOL_GPL(pulsecore_unregister_bypass_charging_cb);

bool pulsecore_bypass_charging_enabled(void)
{
	return atomic_read(&pc_bypass_charging) != 0;
}
EXPORT_SYMBOL_GPL(pulsecore_bypass_charging_enabled);

/*
 * Unified CASS virtual uclamp.min floor for critical-path wakes
 * (BinderPulse sync IPC + LaunchPulse cold launch + CASS Turbo top-app).
 */
unsigned int pulsecore_cass_uclamp_min(struct task_struct *p)
{
	unsigned int bp_uc, fp_uc;

	if (!pc_running() || !p)
		return 0;

	bp_uc = pulsecore_binderpulse_cass_uclamp_min(p);
	fp_uc = pulsecore_framepulse_cass_uclamp_min(p);
	return max(bp_uc, fp_uc);
}
EXPORT_SYMBOL_GPL(pulsecore_cass_uclamp_min);

bool pulsecore_cass_prefer_little(struct task_struct *p)
{
	if (!pc_running() || !p)
		return false;
	return pulsecore_memsched_task_prefer_little(p);
}
EXPORT_SYMBOL_GPL(pulsecore_cass_prefer_little);

static void pc_apply_profile_all(enum pulsecore_profile p)
{
	int i;

	if (p < 0 || p >= PC_PROFILE_MAX)
		return;

	for (i = 0; i < PC_SUBSYS_MAX; i++) {
		if (pc_subsystems[i].registered &&
		    pc_subsystems[i].apply_profile)
			pc_subsystems[i].apply_profile(&pc_profiles[p]);
	}
	atomic_inc(&pc_state_prof_gen);
}

static ssize_t version_show(struct kobject *kobj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n", PULSECORE_VERSION);
}

static ssize_t enabled_show(struct kobject *kobj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", pc_running() ? 1 : 0);
}

static ssize_t enabled_store(struct kobject *kobj, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	atomic_set(&pc_state_enabled, val ? 1 : 0);
	if (!val)
		pc_game_force_exit(true);
	return count;
}

static ssize_t profile_show(struct kobject *kobj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 pulsecore_profile_name(pulsecore_profile()));
}

static ssize_t profile_store(struct kobject *kobj, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	int i;
	size_t len = strcspn(buf, " \t\r\n");

	for (i = 0; i < PC_PROFILE_MAX; i++) {
		if (strlen(pc_profile_names[i]) == len &&
		    !strncmp(buf, pc_profile_names[i], len)) {
			atomic_set(&pc_state_profile, i);
			if (i == PC_PROFILE_BATTERY ||
			    i == PC_PROFILE_GAMING ||
			    i == PC_PROFILE_ULTRA)
				pc_game_force_exit(false);
			pc_apply_profile_all((enum pulsecore_profile)i);
			pr_info("profile set to %s\n", pc_profile_names[i]);
			return count;
		}
	}
	return -EINVAL;
}

static ssize_t available_profiles_show(struct kobject *k,
				       struct kobj_attribute *a, char *buf)
{
	int i;
	ssize_t len = 0;

	for (i = 0; i < PC_PROFILE_MAX; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%s%s",
				 i ? " " : "", pc_profile_names[i]);
	len += scnprintf(buf + len, PAGE_SIZE - len, "\n");
	return len;
}

static ssize_t bypass_charging_show(struct kobject *kobj,
				    struct kobj_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 atomic_read(&pc_bypass_charging) ? 1 : 0);
}

static ssize_t bypass_charging_store(struct kobject *kobj,
				     struct kobj_attribute *a,
				     const char *buf, size_t count)
{
	bool val;
	int prev, ret = 0;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	mutex_lock(&pc_bypass_lock);
	prev = atomic_read(&pc_bypass_charging);
	atomic_set(&pc_bypass_want, val ? 1 : 0);
	atomic_set(&pc_bypass_charging, val ? 1 : 0);
	if (pc_bypass_cb) {
		ret = pc_bypass_cb(pc_bypass_data, val);
		if (ret) {
			atomic_set(&pc_bypass_charging, prev);
			atomic_set(&pc_bypass_want, prev);
		}
	}
	mutex_unlock(&pc_bypass_lock);

	if (ret)
		return ret;
	pulsecore_thermflow_set_external_bypass(val);
	pr_info("hardware bypass_charging set to %d\n", val ? 1 : 0);
	return count;
}

static ssize_t screen_on_show(struct kobject *kobj, struct kobj_attribute *a,
			      char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 pulsecore_screen_is_on() ? 1 : 0);
}

static ssize_t auto_game_mode_show(struct kobject *kobj,
				   struct kobj_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 atomic_read(&pc_auto_game_mode) ? 1 : 0);
}

static ssize_t auto_game_mode_store(struct kobject *kobj,
				    struct kobj_attribute *a,
				    const char *buf, size_t count)
{
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	atomic_set(&pc_auto_game_mode, val ? 1 : 0);
	if (!val)
		pc_game_force_exit(true);
	return count;
}

static ssize_t game_active_show(struct kobject *kobj, struct kobj_attribute *a,
				char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 pulsecore_game_is_active() ? 1 : 0);
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *a,
			   char *buf)
{
	int hw_bypass = atomic_read(&pc_bypass_charging) ? 1 : 0;

	return scnprintf(buf, PAGE_SIZE,
			"enabled=%d profile=%s version=%s bypass_charging=%d screen_on=%d game_active=%d gpu_temp_mc=%d hw_bypass=%d subsys=%d%d%d%d%d%d%d\n",
			pc_running() ? 1 : 0,
			pulsecore_profile_name(pulsecore_profile()),
			PULSECORE_VERSION,
			hw_bypass,
			pulsecore_screen_is_on() ? 1 : 0,
			pulsecore_game_is_active() ? 1 : 0,
			pulsecore_thermflow_gpu_temp_mc(),
			hw_bypass,
			pc_subsystems[PC_SUBSYS_THERMFLOW].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_MEMPULSE].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_MEMSCHED].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_FRAMEPULSE].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_IOFLOW].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_BINDERPULSE].registered ? 1 : 0,
			pc_subsystems[PC_SUBSYS_PULSEGUARD].registered ? 1 : 0);
}

static ssize_t telemetry_show(struct kobject *kobj, struct kobj_attribute *a,
			      char *buf)
{
	ssize_t len = 0;

	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "version=%s\nenabled=%d\nprofile=%s\nscreen_on=%d\nauto_game_mode=%d\ngame_active=%d\nhw_bypass=%d\n",
			 PULSECORE_VERSION,
			 pc_running() ? 1 : 0,
			 pulsecore_profile_name(pulsecore_profile()),
			 pulsecore_screen_is_on() ? 1 : 0,
			 atomic_read(&pc_auto_game_mode) ? 1 : 0,
			 pulsecore_game_is_active() ? 1 : 0,
			 atomic_read(&pc_bypass_charging) ? 1 : 0);
	len += tf_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += mp_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += ms_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += fp_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += io_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += bp_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += pg_telemetry_snprint(buf + len, PAGE_SIZE - len);
	len += pulsecore_pulsegov_telemetry(buf + len, PAGE_SIZE - len);
	len += pulsecore_pulsegpu_telemetry(buf + len, PAGE_SIZE - len);
	return len;
}

static struct kobj_attribute pc_attr_version = __ATTR_RO(version);
static struct kobj_attribute pc_attr_enabled = __ATTR(enabled, 0644,
			enabled_show, enabled_store);
static struct kobj_attribute pc_attr_profile = __ATTR(profile, 0644,
			profile_show, profile_store);
static struct kobj_attribute pc_attr_available = __ATTR_RO(available_profiles);
static struct kobj_attribute pc_attr_bypass_chg = __ATTR(bypass_charging, 0644,
			bypass_charging_show, bypass_charging_store);
static struct kobj_attribute pc_attr_screen_on = __ATTR_RO(screen_on);
static struct kobj_attribute pc_attr_auto_game = __ATTR(auto_game_mode, 0644,
			auto_game_mode_show, auto_game_mode_store);
static struct kobj_attribute pc_attr_game_active = __ATTR_RO(game_active);
static struct kobj_attribute pc_attr_status = __ATTR_RO(status);
static struct kobj_attribute pc_attr_telemetry = __ATTR_RO(telemetry);

static struct attribute *pc_root_attrs[] = {
	&pc_attr_version.attr,
	&pc_attr_enabled.attr,
	&pc_attr_profile.attr,
	&pc_attr_available.attr,
	&pc_attr_bypass_chg.attr,
	&pc_attr_screen_on.attr,
	&pc_attr_auto_game.attr,
	&pc_attr_game_active.attr,
	&pc_attr_status.attr,
	&pc_attr_telemetry.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pc_root);

#ifdef CONFIG_PM_SLEEP
static int pc_pm_notifier_cb(struct notifier_block *nb,
			     unsigned long action, void *data)
{
	switch (action) {
	case PM_SUSPEND_PREPARE:
		pulsecore_set_screen_state(false);
		break;
	case PM_POST_SUSPEND:
		pulsecore_set_screen_state(true);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block pc_pm_nb = {
	.notifier_call = pc_pm_notifier_cb,
};
static bool pc_pm_nb_registered;
#endif

static int __init pulsecore_core_init(void)
{
	unsigned long ram_mb = ((u64)pc_totalram_pages() << (PAGE_SHIFT - 10)) >> 10;
	int ret;

	pc_low_ram_flag = (ram_mb <= 3200UL);

	pc_root_kobj = kobject_create_and_add(PC_ROOT_NAME, kernel_kobj);
	if (!pc_root_kobj)
		return -ENOMEM;

	ret = sysfs_create_groups(pc_root_kobj, pc_root_groups);
	if (ret) {
		pr_err("failed to create root sysfs attrs: %d\n", ret);
		goto err_root;
	}

	ret = thermflow_init();
	if (ret)
		goto err_tf;

	ret = mempulse_init();
	if (ret)
		goto err_mp;

	ret = memsched_init();
	if (ret)
		goto err_ms;

	ret = framepulse_init();
	if (ret)
		goto err_fp;

	ret = ioflow_init();
	if (ret)
		goto err_io;

	ret = binderpulse_init();
	if (ret)
		goto err_bp;

	ret = pulseguard_init();
	if (ret)
		goto err_pg;

	pc_apply_profile_all(pulsecore_profile());
#ifdef CONFIG_PM_SLEEP
	if (!register_pm_notifier(&pc_pm_nb))
		pc_pm_nb_registered = true;
#endif
	smp_wmb();
	atomic_set(&pc_state_enabled, 1);

	pr_info("PulseCore %s loaded (7 subsystems + PulseGov/PulseGPU), profile=%s ram_mb=%lu low_ram=%d\n",
		PULSECORE_VERSION, pulsecore_profile_name(pulsecore_profile()),
		ram_mb, pc_low_ram_flag ? 1 : 0);
	return 0;

err_pg:
	binderpulse_exit();
err_bp:
	ioflow_exit();
err_io:
	framepulse_exit();
err_fp:
	memsched_exit();
err_ms:
	mempulse_exit();
err_mp:
	thermflow_exit();
err_tf:
	sysfs_remove_groups(pc_root_kobj, pc_root_groups);
err_root:
	kobject_put(pc_root_kobj);
	pc_root_kobj = NULL;
	return ret;
}

static void __exit pulsecore_core_exit(void)
{
	atomic_set(&pc_state_enabled, 0);
	smp_mb();

#ifdef CONFIG_PM_SLEEP
	if (pc_pm_nb_registered) {
		unregister_pm_notifier(&pc_pm_nb);
		pc_pm_nb_registered = false;
	}
#endif

	pulseguard_exit();
	binderpulse_exit();
	ioflow_exit();
	framepulse_exit();
	memsched_exit();
	mempulse_exit();
	thermflow_exit();
	flush_work(&pc_bypass_work);
	if (pc_root_kobj) {
		sysfs_remove_groups(pc_root_kobj, pc_root_groups);
		kobject_put(pc_root_kobj);
		pc_root_kobj = NULL;
	}
}

#ifdef CONFIG_OF
/*
 * Fix stock qogirl6.dtsi omission where sprd,qos = <&gpu_qos> is commented out
 * while mali_kbase_config_qogirl6.c still asserts QOS_SEL=1 and programs 0.
 * Attaching sprd,qos before vendor_dlkm loads mali_kbase.ko restores hardware
 * AXI NIC400 priority (arqos=6, awqos=6) with zero vendor_boot/ko rebuild.
 */
static int __init pulsecore_gpu_qos_dt_fixup(void)
{
	struct device_node *gpu_np, *qos_np;
	struct property *prop;
	__be32 *val;

	gpu_np = of_find_compatible_node(NULL, NULL, "sprd,mali-natt");
	if (!gpu_np)
		return 0;

	if (of_find_property(gpu_np, "sprd,qos", NULL)) {
		of_node_put(gpu_np);
		return 0;
	}

	qos_np = of_find_node_by_path("/qos/qos@0");
	if (!qos_np || !qos_np->phandle) {
		of_node_put(qos_np);
		of_node_put(gpu_np);
		return 0;
	}

	prop = kzalloc(sizeof(*prop), GFP_KERNEL);
	val = kmalloc(sizeof(*val), GFP_KERNEL);
	if (prop && val) {
		*val = cpu_to_be32(qos_np->phandle);
		prop->name = "sprd,qos";
		prop->length = sizeof(*val);
		prop->value = val;
		if (!of_add_property(gpu_np, prop)) {
			pr_info("attached sprd,qos phandle 0x%x to Mali GPU (AXI QoS 0 -> 6)\n",
				qos_np->phandle);
		} else {
			kfree(val);
			kfree(prop);
		}
	} else {
		kfree(val);
		kfree(prop);
	}

	of_node_put(qos_np);
	of_node_put(gpu_np);
	return 0;
}
subsys_initcall(pulsecore_gpu_qos_dt_fixup);
#endif

late_initcall(pulsecore_core_init);
module_exit(pulsecore_core_exit);
