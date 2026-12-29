# SPDX-License-Identifier: GPL-2.0-only
# Explicit controls for built-in protocol implementations.
ifeq ($(CONFIG_MODULES)$(CONFIG_NF_CONNTRACK)$(CONFIG_OVERLAY_FS),yyy)
ifeq ($(CONFIG_NF_CONNTRACK_FTP)$(CONFIG_NF_NAT_FTP),yy)
obj-m += nf_conntrack_ftp.o nf_nat_ftp.o
endif
ifeq ($(CONFIG_NF_CONNTRACK_TFTP)$(CONFIG_NF_NAT_TFTP),yy)
obj-m += nf_conntrack_tftp.o nf_nat_tftp.o
endif
ifeq ($(CONFIG_NF_CONNTRACK_IRC)$(CONFIG_NF_NAT_IRC),yy)
obj-m += nf_conntrack_irc.o nf_nat_irc.o
endif
ifeq ($(CONFIG_NF_CONNTRACK_H323)$(CONFIG_NF_NAT_H323),yy)
obj-m += nf_conntrack_h323.o nf_nat_h323.o
endif
ifeq ($(CONFIG_NF_CONNTRACK_SIP)$(CONFIG_NF_NAT_SIP),yy)
obj-m += nf_conntrack_sip.o nf_nat_sip.o
endif
ifeq ($(CONFIG_NF_CONNTRACK_PPTP)$(CONFIG_NF_NAT_PPTP),yy)
obj-m += nf_conntrack_pptp.o nf_nat_pptp.o
endif
endif
