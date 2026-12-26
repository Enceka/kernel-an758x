/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_PCS_AIROHA_H
#define _LINUX_PCS_AIROHA_H

struct airoha_pcs_priv;
struct device_node;
struct phylink_link_state;

struct airoha_pcs_priv *airoha_pcs_get(struct device_node *mac);
int airoha_pcs_config(struct airoha_pcs_priv *priv, int speed);
void airoha_pcs_link_up(struct airoha_pcs_priv *priv);
void airoha_pcs_link_down(struct airoha_pcs_priv *priv);
void airoha_pcs_get_state(struct airoha_pcs_priv *priv,
			  struct phylink_link_state *state);
#endif
