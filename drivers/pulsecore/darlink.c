// SPDX-License-Identifier: GPL-2.0
/* Dar-Link: forward PulseCore game state and touch preferences to a touch IC */
#include <linux/kobject.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/pulsecore.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "pulsecore_internal.h"

static DEFINE_MUTEX(dl_lock);
static const struct pulsecore_touch_ops *dl_ops;
static bool dl_auto = true;
static bool dl_force;
static int dl_dt2w = -1;	/* -1: leave the driver's setting alone */
static int dl_glove = -1;
static int dl_last_err;

static void dl_apply(struct work_struct *work)
{
	int ret, err = 0;

	mutex_lock(&dl_lock);
	if (dl_ops) {
		bool want_game = dl_force ||
			(dl_auto && (pulsecore_game_is_active() ||
				     pulsecore_profile() == PC_PROFILE_GAMING));

		err = dl_ops->set_game_mode(want_game);
		if (dl_dt2w >= 0) {
			ret = dl_ops->set_dt2w(dl_dt2w);
			err = err ? err : ret;
		}
		if (dl_glove >= 0) {
			ret = dl_ops->set_glove_mode(dl_glove);
			err = err ? err : ret;
		}
	}
	dl_last_err = err;
	mutex_unlock(&dl_lock);
}

static DECLARE_WORK(dl_work, dl_apply);

void pulsecore_darlink_kick(void)
{
	queue_work(system_unbound_wq, &dl_work);
}
EXPORT_SYMBOL_GPL(pulsecore_darlink_kick);

int pulsecore_register_touch_ops(const struct pulsecore_touch_ops *ops)
{
	int ret = 0;

	if (!ops || !ops->set_game_mode || !ops->set_dt2w ||
	    !ops->set_glove_mode)
		return -EINVAL;

	mutex_lock(&dl_lock);
	if (dl_ops)
		ret = -EBUSY;
	else
		dl_ops = ops;
	mutex_unlock(&dl_lock);

	if (!ret)
		pulsecore_darlink_kick();
	return ret;
}
EXPORT_SYMBOL_GPL(pulsecore_register_touch_ops);

void pulsecore_unregister_touch_ops(const struct pulsecore_touch_ops *ops)
{
	mutex_lock(&dl_lock);
	if (dl_ops == ops)
		dl_ops = NULL;
	mutex_unlock(&dl_lock);
}
EXPORT_SYMBOL_GPL(pulsecore_unregister_touch_ops);

static ssize_t status_show(struct kobject *k, struct kobj_attribute *a,
			   char *buf)
{
	return sysfs_emit(buf, "touch=%d auto=%d forced=%d game_active=%d dt2w=%d glove=%d last_err=%d\n",
			  !!READ_ONCE(dl_ops), dl_auto, dl_force,
			  pulsecore_game_is_active(), dl_dt2w, dl_glove,
			  dl_last_err);
}

#define DL_ATTR(_name, _var)						\
static ssize_t _name##_show(struct kobject *k,				\
			    struct kobj_attribute *a, char *buf)	\
{									\
	return sysfs_emit(buf, "%d\n", (int)_var);			\
}									\
static ssize_t _name##_store(struct kobject *k,				\
			     struct kobj_attribute *a,			\
			     const char *buf, size_t count)		\
{									\
	bool val;							\
	int ret = kstrtobool(buf, &val);				\
									\
	if (ret)							\
		return ret;						\
	mutex_lock(&dl_lock);						\
	_var = val;							\
	mutex_unlock(&dl_lock);						\
	pulsecore_darlink_kick();					\
	return count;							\
}									\
static struct kobj_attribute _name##_attr = __ATTR_RW(_name)

DL_ATTR(auto_darlink, dl_auto);
DL_ATTR(game_touch, dl_force);
DL_ATTR(dt2w, dl_dt2w);
DL_ATTR(glove_mode, dl_glove);
static struct kobj_attribute status_attr = __ATTR_RO(status);

static struct attribute *dl_attrs[] = {
	&status_attr.attr,
	&auto_darlink_attr.attr,
	&game_touch_attr.attr,
	&dt2w_attr.attr,
	&glove_mode_attr.attr,
	NULL,
};

static const struct attribute_group dl_group = {
	.name = "darlink",
	.attrs = dl_attrs,
};

int __init darlink_init(struct kobject *root)
{
	return sysfs_create_group(root, &dl_group);
}
