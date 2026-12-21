/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2015-2016 Intel Corp. All rights reserved
 * Unisoc RPMB interface header (namespaced from upstream 6.18 <linux/rpmb.h>)
 */
#ifndef __SPRD_RPMB_H__
#define __SPRD_RPMB_H__

#include <linux/types.h>
#include <linux/device.h>
#include <linux/cdev.h>
#include <uapi/linux/rpmb.h>
#include <linux/kref.h>

/**
 * enum sprd_rpmb_type - type of underlying storage technology
 *
 * @SPRD_RPMB_TYPE_ANY   : any type used for search only
 * @SPRD_RPMB_TYPE_EMMC  : emmc (JESD84-B50.1)
 * @SPRD_RPMB_TYPE_UFS   : UFS (JESD220)
 * @SPRD_RPMB_TYPE_SIM   : Simulation Device type
 * @SPRD_RPMB_TYPE_MAX   : upper sentinel
 */
enum sprd_rpmb_type {
	SPRD_RPMB_TYPE_ANY = 0,
	SPRD_RPMB_TYPE_EMMC,
	SPRD_RPMB_TYPE_UFS,
	SPRD_RPMB_TYPE_SIM,
	SPRD_RPMB_TYPE_MAX = SPRD_RPMB_TYPE_SIM
};

extern const struct class sprd_rpmb_class;

/**
 * struct sprd_rpmb_cmd: rpmb access command
 *
 * @flags:   command flags
 *      0 - read command
 *      1 - write command RPMB_F_WRITE
 *      2 - reliable write RPMB_F_REL_WRITE
 * @nframes: number of rpmb frames in the command
 * @frames:  list of rpmb frames
 */
struct sprd_rpmb_cmd {
	u32 flags;
	u32 nframes;
	struct rpmb_frame *frames __aligned(8);
};

/**
 * struct sprd_rpmb_data - rpmb data be transmitted in RPMB request
 *
 * @req_type: request type (program key, read, write, write counter)
 * @icmd:     list of input frames
 * @ocmd:     list of result frames
 */
struct sprd_rpmb_data {
	u16 req_type;
	struct sprd_rpmb_cmd icmd;
	struct sprd_rpmb_cmd ocmd;
};

/**
 * struct sprd_rpmb_ops - RPMB ops to be implemented by underlying block device
 *
 * @cmd_seq        : send RPMB command sequence to the RPMB partition
 *                   backed by the disk
 * @type           : block device type
 * @dev_id         : unique device identifier
 * @dev_id_len     : unique device identifier length
 * @reliable_wr_cnt: number of sectors that can be written in one access
 */
struct sprd_rpmb_ops {
	int (*cmd_seq)(struct device *dev, struct sprd_rpmb_cmd *cmds, u32 ncmds);
	enum sprd_rpmb_type type;
	const u8 *dev_id;
	size_t dev_id_len;
	u16 reliable_wr_cnt;
};

/**
 * struct sprd_rpmb_dev - device which can support RPMB partition
 *
 * @lock       : the device lock
 * @dev        : device
 * @id         : device id
 * @cdev       : character dev
 * @status     : device status
 * @ops        : operation exported by block layer
 */
struct sprd_rpmb_dev {
	struct mutex lock; /* device serialization lock */
	struct device dev;
	int    id;
#if IS_ENABLED(CONFIG_RPMB_INTF_DEV)
	struct cdev cdev;
	unsigned long status;
#endif /* CONFIG_RPMB_INTF_DEV */
	const struct sprd_rpmb_ops *ops;
};

#define to_sprd_rpmb_dev(x) container_of((x), struct sprd_rpmb_dev, dev)

#if IS_ENABLED(CONFIG_RPMB_INTF_DEV)
struct sprd_rpmb_dev *sprd_rpmb_dev_get(struct sprd_rpmb_dev *rdev);
void sprd_rpmb_dev_put(struct sprd_rpmb_dev *rdev);
struct sprd_rpmb_dev *sprd_rpmb_dev_find_by_device(struct device *parent);
struct sprd_rpmb_dev *sprd_rpmb_dev_get_by_type(enum sprd_rpmb_type type);
struct sprd_rpmb_dev *sprd_rpmb_dev_register(struct device *dev,
					     const struct sprd_rpmb_ops *ops);
struct sprd_rpmb_dev *sprd_rpmb_dev_find_device(const void *data,
			int (*match)(struct device *dev, const void *data));
int sprd_rpmb_dev_unregister(struct device *dev);
int sprd_rpmb_cmd_seq(struct sprd_rpmb_dev *rdev,
		      struct sprd_rpmb_cmd *cmds, u32 ncmds);
int sprd_rpmb_cmd_req(struct sprd_rpmb_dev *rdev, struct sprd_rpmb_data *data);

#else
static inline struct sprd_rpmb_dev *sprd_rpmb_dev_get(struct sprd_rpmb_dev *rdev)
{
	return NULL;
}

static inline void sprd_rpmb_dev_put(struct sprd_rpmb_dev *rdev) { }

static inline struct sprd_rpmb_dev *
sprd_rpmb_dev_find_by_device(struct device *parent)
{
	return NULL;
}

static inline struct sprd_rpmb_dev *
sprd_rpmb_dev_get_by_type(enum sprd_rpmb_type type)
{
	return NULL;
}

static inline struct sprd_rpmb_dev *
sprd_rpmb_dev_register(struct device *dev, const struct sprd_rpmb_ops *ops)
{
	return NULL;
}

static inline int sprd_rpmb_dev_unregister(struct device *dev)
{
	return 0;
}

static inline int sprd_rpmb_cmd_seq(struct sprd_rpmb_dev *rdev,
				    struct sprd_rpmb_cmd *cmds, u32 ncmds)
{
	return 0;
}

static inline int sprd_rpmb_cmd_req(struct sprd_rpmb_dev *rdev,
				    struct sprd_rpmb_data *data)
{
	return 0;
}

#endif /* CONFIG_RPMB_INTF_DEV */

#endif /* __SPRD_RPMB_H__ */
