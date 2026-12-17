// SPDX-License-Identifier: GPL-2.0-only
/* Legacy Android driver-state ABI for pipa's built-in native ath11k. */
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/uaccess.h>
#include <net/cfg80211.h>
#include <net/net_namespace.h>

static ssize_t pipa_wlan_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *pos)
{
	struct net_device *ndev, *iter;
	struct device *parent;
	struct wiphy *wiphy;
	char command[4] = {};
	bool off;
	int ret = 0;

	if (count != 2 && count != 3)
		return -EINVAL;
	if (copy_from_user(command, buf, count))
		return -EFAULT;
	off = count == 3 && !memcmp(command, "OFF", 3);
	if (!off && !(command[0] == 'O' && command[1] == 'N' &&
		      (count == 2 || command[2] == '\0')))
		return -EINVAL;

	rtnl_lock();
	ndev = __dev_get_by_name(&init_net, "wlan0");
	if (!ndev || !ndev->ieee80211_ptr) {
		ret = -ENODEV;
		goto out;
	}
	wiphy = ndev->ieee80211_ptr->wiphy;
	parent = wiphy_dev(wiphy);
	if (!parent || !parent->driver ||
	    strcmp(parent->driver->name, "ath11k_pci")) {
		ret = -ENODEV;
		goto out;
	}
	/* ON checks registered hardware; nl80211 owns interface activation.
	 * OFF closes all interfaces on this radio, but does not unload the
	 * built-in PCI driver or claim that the shared WCN power rail is off.
	 */
	if (off)
		for_each_netdev(&init_net, iter)
			if (iter->ieee80211_ptr &&
			    iter->ieee80211_ptr->wiphy == wiphy)
				dev_close(iter);
out:
	rtnl_unlock();
	return ret ? ret : count;
}

static const struct file_operations pipa_wlan_fops = {
	.owner = THIS_MODULE,
	.write = pipa_wlan_write,
	.open = nonseekable_open,
};

static struct miscdevice pipa_wlan_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "wlan",
	.fops = &pipa_wlan_fops,
	.mode = 0600,
};
module_misc_device(pipa_wlan_device);
MODULE_DESCRIPTION("Pipa legacy WLAN state control for native ath11k");
MODULE_LICENSE("GPL");
