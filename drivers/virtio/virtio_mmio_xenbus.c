// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (c) 2026, Invisible Things Lab
 *
 * Author: Val Packett <val@invisiblethingslab.com>
 *
 * This module manages a virtio-mmio platform device via xenbus, allowing
 * the Xen toolstack to manage the lifecycle of the device.
 */

#include <linux/module.h>
#include <linux/platform_device.h>

#include <xen/xen.h>
#include <xen/xenbus.h>
#include <xen/events.h>

/*
 * NOTE: Xen on Arm uses bare "virtio" as the ID; those devices' xenbus entries
 * should *not* be touched by the guest at all, the intention there is to not
 * have any Xen specific support in the guest. We can't replicate that with
 * x86_64 PVH domains, as there's no generic interrupt controller in those!
 *
 * The guest allocating an event channel and binding it to an IRQ, as we do
 * below in virtio_mmio_xen_initwait, is the *only* way to get interrupts.
 */
#define VIRTIO_MMIO_XEN_ID "virtio-mmio"

struct virtio_mmio_xen_info {
	struct resource resources[2];
	struct platform_device *pdev;
	evtchn_port_t evtchn;
};

static int virtio_mmio_xen_probe(struct xenbus_device *dev,
				 const struct xenbus_device_id *id)
{
	struct virtio_mmio_xen_info *info;

	xenbus_switch_state(dev, XenbusStateInitialising);

	info = devm_kzalloc_obj(&dev->dev, *info);
	if (!info) {
		xenbus_dev_fatal(dev, -ENOMEM, "allocating info structure");
		return -ENOMEM;
	}

	dev_set_drvdata(&dev->dev, info);

	return xenbus_switch_state(dev, XenbusStateInitWait);
}

static int virtio_mmio_xen_initwait(struct xenbus_device *dev)
{
	struct virtio_mmio_xen_info *info = dev_get_drvdata(&dev->dev);

	char *sizestr __free(kfree) = NULL;
	unsigned long long base, size, end;
	evtchn_port_t evtchn;
	int err, irq;

	err = xenbus_scanf(XBT_NIL, dev->otherend, "base", "0x%llx", &base);
	if (err < 0) {
		dev_err(&dev->dev, "failed to read 'base': %d\n", err);
		return err;
	}

	sizestr = xenbus_read(XBT_NIL, dev->otherend, "size", NULL);
	if (XENBUS_IS_ERR_READ(sizestr)) {
		dev_err(&dev->dev, "failed to read 'size': %ld\n",
			PTR_ERR(sizestr));
		return PTR_ERR(sizestr);
	}
	size = memparse(sizestr, NULL);

	if (size == 0) {
		dev_err(&dev->dev, "size is zero\n");
		return -EINVAL;
	}

	if (!IS_ALIGNED(size, PAGE_SIZE)) {
		dev_err(&dev->dev, "size 0x%llx is not page aligned\n", size);
		return -EINVAL;
	}

	if (check_add_overflow(base, size, &end)) {
		dev_err(&dev->dev, "base 0x%llx + size 0x%llx overflows\n",
			base, size);
		return -EOVERFLOW;
	}

	info->resources[0].flags = IORESOURCE_MEM;
	info->resources[0].start = base;
	info->resources[0].end = end - 1;

	err = xenbus_alloc_evtchn(dev, &evtchn);
	if (err)
		return err;

	irq = bind_evtchn_to_irq(evtchn);
	if (irq < 0) {
		err = irq;
		xenbus_free_evtchn(dev, evtchn);
		return err;
	}

	err = xenbus_printf(XBT_NIL, dev->nodename, "event-channel", "%u",
			    evtchn);
	if (err) {
		evtchn_put(evtchn); /* unbinds irq *and* frees evtchn */
		return err;
	}

	info->evtchn = evtchn;
	info->resources[1].flags = IORESOURCE_IRQ;
	info->resources[1].start = info->resources[1].end = irq;

	xenbus_switch_state(dev, XenbusStateInitialised);
	return 0;
}

static int virtio_mmio_xen_connect(struct xenbus_device *dev)
{
	struct virtio_mmio_xen_info *info = dev_get_drvdata(&dev->dev);
	int err;

	info->pdev = platform_device_register_resndata(
		&dev->dev, "virtio-mmio", PLATFORM_DEVID_AUTO, info->resources,
		ARRAY_SIZE(info->resources), NULL, 0);

	if (IS_ERR(info->pdev)) {
		err = PTR_ERR(info->pdev);
		info->pdev = NULL;
		dev_warn(&dev->dev, "pdev registration failed: %d\n", err);
		return err;
	}

	xenbus_switch_state(dev, XenbusStateConnected);
	return 0;
}

static void virtio_mmio_xen_stop(struct xenbus_device *dev)
{
	struct virtio_mmio_xen_info *info = dev_get_drvdata(&dev->dev);

	if (info->pdev)
		platform_device_unregister(info->pdev);
	info->pdev = NULL;

	if (info->evtchn) {
		evtchn_put(info->evtchn); /* unbinds irq *and* frees evtchn */
		info->evtchn = 0;
		info->resources[1].start = info->resources[1].end = 0;
	}
}

static void virtio_mmio_xen_disconnect(struct xenbus_device *dev)
{
	if (dev->state == XenbusStateClosed)
		return;

	virtio_mmio_xen_stop(dev);
	xenbus_switch_state(dev, XenbusStateInitialising);
}

static void virtio_mmio_xen_backend_changed(struct xenbus_device *dev,
					    enum xenbus_state backend_state)
{
	int err;

	if (!dev_get_drvdata(&dev->dev))
		return;

	switch (backend_state) {
	case XenbusStateReconfiguring:
	case XenbusStateReconfigured:
	case XenbusStateInitialised:
		break;

	case XenbusStateInitialising:
		/* Recovering after backend unexpected closure. */
		virtio_mmio_xen_disconnect(dev);
		break;

	case XenbusStateInitWait:
		/* Recovering after backend unexpected closure. */
		virtio_mmio_xen_disconnect(dev);

		err = virtio_mmio_xen_initwait(dev);
		if (err)
			xenbus_dev_fatal(dev, err, "%s",
					 "initializing frontend");
		break;

	case XenbusStateConnected:
		if (dev->state != XenbusStateInitialised) {
			dev_warn(&dev->dev, "state %d on connect", dev->state);
			break;
		}

		err = virtio_mmio_xen_connect(dev);
		if (err)
			xenbus_dev_fatal(dev, err, "%s",
					 "initializing frontend");
		break;

	case XenbusStateUnknown:
	case XenbusStateClosed:
		if (dev->state == XenbusStateClosed)
			break;
		fallthrough; /* Missed the backend's Closing state. */

	case XenbusStateClosing:
		virtio_mmio_xen_disconnect(dev);
		break;

	default:
		xenbus_dev_fatal(dev, -EINVAL, "saw state %d at backend",
				 backend_state);
		break;
	}
}

static const struct xenbus_device_id virtio_mmio_xen_ids[] = {
	{ VIRTIO_MMIO_XEN_ID },
	{ "" },
};

static struct xenbus_driver virtio_mmio_xen_driver = {
	.ids = virtio_mmio_xen_ids,
	.probe = virtio_mmio_xen_probe,
	.remove = virtio_mmio_xen_disconnect,
	.otherend_changed = virtio_mmio_xen_backend_changed,
};

static int __init virtio_mmio_xen_init(void)
{
	if (xen_domain())
		return xenbus_register_frontend(&virtio_mmio_xen_driver);

	return 0;
}

static void __exit virtio_mmio_xen_exit(void)
{
	if (xen_domain())
		xenbus_unregister_driver(&virtio_mmio_xen_driver);
}

module_init(virtio_mmio_xen_init);
module_exit(virtio_mmio_xen_exit);

MODULE_AUTHOR("Val Packett <val@invisiblethingslab.com>");
MODULE_DESCRIPTION("Xen bus driver for memory mapped virtio devices");
MODULE_LICENSE("GPL");
MODULE_ALIAS("xen:" VIRTIO_MMIO_XEN_ID);
