/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _AIROHA_PON_TRANSACTION_H_
#define _AIROHA_PON_TRANSACTION_H_

/* Included after the netdev operations and the PON transmit entry point. */
static struct airoha_gdm_dev *airoha_pon_update_dev(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev;

	if (!netdev || netdev->netdev_ops != &airoha_netdev_ops)
		return ERR_PTR(-EINVAL);
	dev = netdev_priv(netdev);
	if (!dev->pon || !dev->pon->retirement)
		return ERR_PTR(-EOPNOTSUPP);
	return dev;
}

static u32 airoha_pon_table_channels(const struct airoha_pon_flow_table *table,
				   u32 tag)
{
	u32 mask = 0;
	unsigned int i;

	if (tag & AIROHA_PON_QDMA_VALID)
		mask |= BIT(FIELD_GET(AIROHA_PON_QDMA_TCONT_MASK, tag));
	if (table)
		for (i = 0; i < table->count; i++)
			mask |= BIT(FIELD_GET(AIROHA_PON_QDMA_TCONT_MASK,
					     table->entries[i].tag));
	return mask;
}

static u32 airoha_pon_mapping_channels(struct airoha_gdm_dev *dev)
{
	lockdep_assert_held(&dev->pon->config_lock);
	return airoha_pon_table_channels(
		rcu_dereference_protected(dev->pon->flow_table,
					  lockdep_is_held(&dev->pon->config_lock)),
		READ_ONCE(dev->pon->qdma_tag));
}

int airoha_eth_pon_update_begin(struct net_device *netdev, u32 channel_mask)
{
	struct airoha_gdm_dev *dev = airoha_pon_update_dev(netdev);
	struct airoha_pon_retirement *state;
	struct airoha_eth *eth;
	unsigned int channel;
	int err;

	if (IS_ERR(dev))
		return PTR_ERR(dev);
	eth = dev->eth;
	state = dev->pon->retirement;
	mutex_lock(&dev->pon->config_lock);
	dev->pon->update_ready = false;
	WRITE_ONCE(dev->pon->update_blocked, true);
	dev->pon->update_channels |= channel_mask | airoha_pon_mapping_channels(dev);
	/* Both data and control TX check the gate inside an RCU read section.
	 * Drain pre-existing readers before waiting on descriptor completions.
	 */
	netif_tx_disable(netdev);
	ros_ppe_pon_gate(netdev, true);
	synchronize_net();
	err = -ETIMEDOUT;
	if (!wait_event_timeout(dev->pon->tx_wait, !atomic_read(&dev->pon->tx_pending),
				msecs_to_jiffies(100)))
		goto unlock;

	/* Repair a failed whole-register restore before touching another channel. */
	if (state->restore_pending) {
		err = airoha_pon_channel_retire(eth, state, state->active_channel);
		if (err)
			goto unlock;
	}
	for (channel = 0; channel < AIROHA_PON_RETIRE_CHANNELS; channel++) {
		if (!(dev->pon->update_channels & BIT(channel)))
			continue;
		err = airoha_pon_channel_close(eth, state, channel);
		if (err)
			goto unlock;
	}
	for (channel = 0; channel < AIROHA_PON_RETIRE_CHANNELS; channel++) {
		if (!(dev->pon->update_channels & BIT(channel)))
			continue;
		err = airoha_pon_channel_retire(eth, state, channel);
		if (err)
			goto unlock;
	}
	dev->pon->update_ready = true;
	err = 0;
unlock:
	mutex_unlock(&dev->pon->config_lock);
	return err;
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_update_begin);

int airoha_eth_pon_update_end(struct net_device *netdev)
{
	struct airoha_gdm_dev *dev = airoha_pon_update_dev(netdev);
	struct airoha_pon_retirement *state;
	struct airoha_eth *eth;
	unsigned int channel;
	int err;

	if (IS_ERR(dev))
		return PTR_ERR(dev);
	eth = dev->eth;
	state = dev->pon->retirement;
	mutex_lock(&dev->pon->config_lock);
	err = -EBUSY;
	if (!dev->pon->update_ready)
		goto unlock;
	for (channel = 0; channel < AIROHA_PON_RETIRE_CHANNELS; channel++) {
		if (!(dev->pon->update_channels & BIT(channel)))
			continue;
		err = airoha_pon_channel_reopen(eth, state, channel);
		if (err)
			goto reclose;
	}
	dev->pon->update_channels = 0;
	dev->pon->update_ready = false;
	/* Mapping writes precede release of the gate. TX readers use RCU. */
	smp_store_release(&dev->pon->update_blocked, false);
	ros_ppe_pon_gate(netdev, false);
	smp_mb(); /* Order the gate change before checking stopped queues. */
	if (netif_running(netdev) && netif_carrier_ok(netdev))
		netif_tx_wake_all_queues(netdev);
	airoha_pon_wake_control(dev);
	err = 0;
	goto unlock;
reclose:
	/* No CPU or offloaded TX was admitted during this partial reopen.
	 * Preserve the first failure and retry the entire transaction via begin.
	 */
	dev->pon->update_ready = false;
	for (channel = 0; channel < AIROHA_PON_RETIRE_CHANNELS; channel++)
		if (dev->pon->update_channels & BIT(channel))
			airoha_pon_channel_close(eth, state, channel);
unlock:
	mutex_unlock(&dev->pon->config_lock);
	return err;
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_update_end);

#endif
