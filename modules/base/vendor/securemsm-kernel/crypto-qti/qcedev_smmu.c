// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/qce: maps DMA-BUFs for the crypto engine.
 *
 * TrustZone uses the crypto engine to decrypt protected video straight into the
 * video buffers. The engine reaches memory through the SMMU, so the buffers have
 * to be mapped for it first. This driver maps them and returns the address, and
 * does nothing else: the engine itself is left to TrustZone, so none of the
 * cipher, hash and offload requests of Qualcomm's qcedev exist here.
 *
 * Reduced from crypto-qti/qcedev_smmu.c and crypto-qti/qcedev.c of Qualcomm's
 * securemsm-kernel. The device node, the two requests and their structures
 * (uapi/linux/qcedev.h) are the same.
 *
 * Copyright (c) 2015-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interconnect.h>
#include <linux/iommu.h>
#include <linux/list.h>
#include <linux/mem-buf.h>
#include <linux/mem-buf-exporter.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/qcedev.h>

/* Qualcomm's vote for the path to memory (CRYPTO_AVG_BW and CRYPTO_PEAK_BW), in kBps */
#define QCEDEV_BW	384

struct qcedev {
	struct miscdevice misc;
	struct device *dev;
	struct icc_path *path;
	/* The context banks: for buffers Linux owns, and for buffers lent to secure_vmid */
	struct device *normal;
	struct device *secure;
	u32 secure_vmid;
};

struct qcedev_client {
	struct qcedev *qcedev;
	struct mutex lock;	/* protects maps and everything in it */
	struct list_head maps;
};

struct qcedev_map {
	struct list_head node;
	struct dma_buf *buf;
	struct dma_buf_attachment *attach;
	struct sg_table *table;
	unsigned int users;
};

/* The context bank that may reach the buffer */
static struct device *qcedev_bank(struct qcedev *qcedev, struct dma_buf *buf)
{
	int *vmids, *perms;
	int count, ret;
	bool secure;

	if (mem_buf_dma_buf_exclusive_owner(buf))
		return qcedev->normal;

	ret = mem_buf_dma_buf_copy_vmperm(buf, &vmids, &perms, &count);
	if (ret)
		return ERR_PTR(ret);
	secure = count == 1 && vmids[0] == qcedev->secure_vmid;
	kfree(vmids);
	kfree(perms);
	return secure ? qcedev->secure : ERR_PTR(-EPERM);
}

static struct qcedev_map *qcedev_map_create(struct qcedev *qcedev, struct dma_buf *buf)
{
	struct mem_buf_vmperm *vmperm = to_mem_buf_vmperm(buf);
	struct qcedev_map *map;
	struct device *bank;
	int ret;

	if (IS_ERR(vmperm))
		return ERR_CAST(vmperm);

	map = kzalloc(sizeof(*map), GFP_KERNEL);
	if (!map)
		return ERR_PTR(-ENOMEM);

	/* A pinned buffer cannot be lent, so none is lent while the normal bank maps it. */
	mem_buf_vmperm_pin(vmperm);
	bank = qcedev_bank(qcedev, buf);
	if (IS_ERR(bank)) {
		ret = PTR_ERR(bank);
		goto err_unpin;
	}

	map->attach = dma_buf_attach(buf, bank);
	if (IS_ERR(map->attach)) {
		ret = PTR_ERR(map->attach);
		goto err_unpin;
	}

	map->table = dma_buf_map_attachment_unlocked(map->attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(map->table)) {
		ret = PTR_ERR(map->table);
		goto err_detach;
	}

	/* The caller gets one address, so the mapping has to be one piece. */
	if (map->table->nents != 1) {
		ret = -EINVAL;
		goto err_unmap;
	}

	get_dma_buf(buf);
	map->buf = buf;
	return map;

err_unmap:
	dma_buf_unmap_attachment_unlocked(map->attach, map->table, DMA_BIDIRECTIONAL);
err_detach:
	dma_buf_detach(buf, map->attach);
err_unpin:
	mem_buf_vmperm_unpin(vmperm);
	kfree(map);
	dev_err_ratelimited(qcedev->dev, "cannot map a buffer: %d\n", ret);
	return ERR_PTR(ret);
}

static void qcedev_map_destroy(struct qcedev_map *map)
{
	dma_buf_unmap_attachment_unlocked(map->attach, map->table, DMA_BIDIRECTIONAL);
	dma_buf_detach(map->buf, map->attach);
	mem_buf_vmperm_unpin(to_mem_buf_vmperm(map->buf));
	dma_buf_put(map->buf);
	kfree(map);
}

/* Buffers are told apart by the DMA-BUF. A file descriptor can stand for another buffer later. */
static struct qcedev_map *qcedev_map_find(struct qcedev_client *client, struct dma_buf *buf)
{
	struct qcedev_map *map;

	list_for_each_entry(map, &client->maps, node)
		if (map->buf == buf)
			return map;
	return NULL;
}

static int qcedev_map_buf(struct qcedev_client *client, struct qcedev_map_buf_req __user *arg)
{
	struct qcedev_map_buf_req req;
	struct qcedev_map *map;
	struct dma_buf *buf;
	u32 offset, size;
	int ret = 0;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	offset = req.fd_offset[0];
	size = req.fd_size[0];
	/* The structure has room for 16 buffers, the library sends one. */
	if (req.num_fds != 1 || offset >= size)
		return -EINVAL;

	buf = dma_buf_get(req.fd[0]);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	mutex_lock(&client->lock);
	map = qcedev_map_find(client, buf);
	if (!map) {
		map = qcedev_map_create(client->qcedev, buf);
		if (IS_ERR(map)) {
			ret = PTR_ERR(map);
			goto unlock;
		}
		list_add(&map->node, &client->maps);
	}

	if (size > sg_dma_len(map->table->sgl))
		ret = -EINVAL;
	else if (map->users == UINT_MAX)
		ret = -EOVERFLOW;
	else if (put_user((__u64)sg_dma_address(map->table->sgl) + offset, &arg->buf_vaddr[0]))
		ret = -EFAULT;
	else
		map->users++;

	if (!map->users) {
		list_del(&map->node);
		qcedev_map_destroy(map);
	}
unlock:
	mutex_unlock(&client->lock);
	dma_buf_put(buf);
	return ret;
}

static int qcedev_unmap_buf(struct qcedev_client *client, struct qcedev_unmap_buf_req __user *arg)
{
	struct qcedev_unmap_buf_req req;
	struct qcedev_map *map;
	struct dma_buf *buf;
	int ret = 0;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (req.num_fds != 1)
		return -EINVAL;

	buf = dma_buf_get(req.fd[0]);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	mutex_lock(&client->lock);
	map = qcedev_map_find(client, buf);
	if (!map) {
		dev_err_ratelimited(client->qcedev->dev, "this buffer is not mapped\n");
		ret = -EINVAL;
	} else if (!--map->users) {
		list_del(&map->node);
		qcedev_map_destroy(map);
	}
	mutex_unlock(&client->lock);
	dma_buf_put(buf);
	return ret;
}

static long qcedev_file_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct qcedev_client *client = file->private_data;

	switch (cmd) {
	case QCEDEV_IOCTL_MAP_BUF_REQ:
		return qcedev_map_buf(client, (void __user *)arg);
	case QCEDEV_IOCTL_UNMAP_BUF_REQ:
		return qcedev_unmap_buf(client, (void __user *)arg);
	default:
		return -ENOTTY;
	}
}

static int qcedev_open(struct inode *inode, struct file *file)
{
	struct qcedev *qcedev = container_of(file->private_data, struct qcedev, misc);
	struct qcedev_client *client;
	int ret;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;

	/* TrustZone uses the engine while the node is open, so the path to memory stays voted. */
	ret = pm_runtime_resume_and_get(qcedev->dev);
	if (ret) {
		kfree(client);
		return ret;
	}

	client->qcedev = qcedev;
	mutex_init(&client->lock);
	INIT_LIST_HEAD(&client->maps);
	file->private_data = client;
	return 0;
}

static int qcedev_release(struct inode *inode, struct file *file)
{
	struct qcedev_client *client = file->private_data;
	struct qcedev_map *map, *next;

	list_for_each_entry_safe(map, next, &client->maps, node)
		qcedev_map_destroy(map);
	pm_runtime_put(client->qcedev->dev);
	kfree(client);
	return 0;
}

static const struct file_operations qcedev_fops = {
	.owner = THIS_MODULE,
	.open = qcedev_open,
	.release = qcedev_release,
	.unlocked_ioctl = qcedev_file_ioctl,
};

static int qcedev_suspend(struct device *dev)
{
	struct qcedev *qcedev = dev_get_drvdata(dev);
	int ret = icc_set_bw(qcedev->path, 0, 0);

	/* An error would block every later open, and system sleep while the node is open. */
	if (ret)
		dev_err(dev, "the path to memory stays voted: %d\n", ret);
	return 0;
}

static int qcedev_resume(struct device *dev)
{
	struct qcedev *qcedev = dev_get_drvdata(dev);

	return icc_set_bw(qcedev->path, QCEDEV_BW, QCEDEV_BW);
}

/* In system sleep the vote goes too, whether the node is open or not. */
static DEFINE_RUNTIME_DEV_PM_OPS(qcedev_pm_ops, qcedev_suspend, qcedev_resume, NULL);

static struct platform_driver qcedev_driver;

/* A child node of the engine, with the SMMU stream of one of the two kinds of buffers */
static int qcedev_bank_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcedev *qcedev;
	int ret;

	if (dev->parent->driver != &qcedev_driver.driver)
		return dev_err_probe(dev, -ENODEV, "not a child of the engine\n");
	qcedev = dev_get_drvdata(dev->parent);

	if (!device_iommu_mapped(dev))
		return dev_err_probe(dev, -ENODEV, "no SMMU\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	/* A buffer becomes one range of addresses, however many pieces its memory has. */
	dma_set_max_seg_size(dev, UINT_MAX);
	dma_set_seg_boundary(dev, ULONG_MAX);

	if (!of_property_read_bool(dev->of_node, "qcom,secure-context-bank")) {
		qcedev->normal = dev;
		return 0;
	}
	ret = of_property_read_u32(dev->of_node, "qcom,iommu-vmid", &qcedev->secure_vmid);
	if (ret)
		return ret;
	qcedev->secure = dev;
	return 0;
}

static int qcedev_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcedev *qcedev;
	int ret;

	qcedev = devm_kzalloc(dev, sizeof(*qcedev), GFP_KERNEL);
	if (!qcedev)
		return -ENOMEM;
	qcedev->dev = dev;
	platform_set_drvdata(pdev, qcedev);

	qcedev->path = devm_of_icc_get(dev, "data_path");
	if (IS_ERR(qcedev->path))
		return dev_err_probe(dev, PTR_ERR(qcedev->path), "no path to memory\n");

	ret = devm_of_platform_populate(dev);
	if (ret)
		return ret;
	if (!qcedev->normal || !qcedev->secure)
		return dev_err_probe(dev, -ENODEV, "a context bank is missing\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	qcedev->misc.minor = MISC_DYNAMIC_MINOR;
	qcedev->misc.name = "qce";
	qcedev->misc.fops = &qcedev_fops;
	qcedev->misc.parent = dev;
	return misc_register(&qcedev->misc);
}

static void qcedev_remove(struct platform_device *pdev)
{
	struct qcedev *qcedev = platform_get_drvdata(pdev);

	misc_deregister(&qcedev->misc);
}

static const struct of_device_id qcedev_bank_match[] = {
	{ .compatible = "qcom,qcedev,context-bank" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcedev_bank_match);

static struct platform_driver qcedev_bank_driver = {
	.probe = qcedev_bank_probe,
	.driver = {
		.name = "qcedev-bank",
		.of_match_table = qcedev_bank_match,
		.suppress_bind_attrs = true,
	},
};

static const struct of_device_id qcedev_match[] = {
	{ .compatible = "qcom,qcedev" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcedev_match);

static struct platform_driver qcedev_driver = {
	.probe = qcedev_probe,
	.remove = qcedev_remove,
	.driver = {
		.name = "qcedev",
		.of_match_table = qcedev_match,
		.pm = pm_ptr(&qcedev_pm_ops),
		.suppress_bind_attrs = true,
	},
};

/* The banks come first: they have to be bound when the engine's probe adds their devices. */
static struct platform_driver * const qcedev_drivers[] = {
	&qcedev_bank_driver,
	&qcedev_driver,
};

static int __init qcedev_init(void)
{
	return platform_register_drivers(qcedev_drivers, ARRAY_SIZE(qcedev_drivers));
}
module_init(qcedev_init);

static void __exit qcedev_exit(void)
{
	platform_unregister_drivers(qcedev_drivers, ARRAY_SIZE(qcedev_drivers));
}
module_exit(qcedev_exit);

MODULE_DESCRIPTION("Maps DMA-BUFs for the Qualcomm crypto engine");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
