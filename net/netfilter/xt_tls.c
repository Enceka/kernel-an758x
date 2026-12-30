// SPDX-License-Identifier: GPL-2.0-only
/* RouterOS revision zero TLS host match, for a complete ClientHello in one skb. */
#include <linux/ctype.h>
#include <linux/module.h>
#include <linux/netfilter/x_tables.h>
#include <linux/tcp.h>
#include <linux/unaligned.h>

struct xt_tls_info {
	u8 invert;
	char pattern[255];
};

struct tls_cursor {
	const struct sk_buff *skb;
	unsigned int pos, end;
};

static const u8 *take(struct tls_cursor *c, unsigned int len, u8 *buf)
{
	const u8 *p;

	if (len > c->end - c->pos)
		return NULL;
	p = skb_header_pointer(c->skb, c->pos, len, buf);
	c->pos += len;
	return p;
}

/* Consume a length-prefixed field and optionally open a bounded subcursor. */
static bool vector(struct tls_cursor *c, int width, unsigned int min,
		   unsigned int max, struct tls_cursor *field)
{
	u8 buf[3];
	const u8 *p = take(c, width, buf);
	unsigned int len = 0;

	if (!p)
		return false;
	while (width--)
		len = (len << 8) | *p++;
	if (len < min || len > max || len > c->end - c->pos)
		return false;
	if (field)
		*field = (struct tls_cursor){ c->skb, c->pos, c->pos + len };
	c->pos += len;
	return true;
}

static bool host_match(const char *pat, const u8 *host, unsigned int len)
{
	const char *retry = NULL;
	unsigned int i = 0, start = 0;

	while (i < len) {
		if (*pat == '*') {
			retry = ++pat;
			start = i;
		} else if (*pat == '?' || tolower(*pat) == tolower(host[i])) {
			pat++;
			i++;
		} else if (retry) {
			pat = retry;
			i = ++start;
		} else {
			return false;
		}
	}
	while (*pat == '*')
		pat++;
	return !*pat;
}

static bool server_name(struct tls_cursor ext, const char *pat, bool *matched)
{
	struct tls_cursor list, name;
	bool found = false;
	u8 type, buf[255];

	if (!vector(&ext, 2, 1, U16_MAX, &list) || ext.pos != ext.end)
		return false;
	while (list.pos < list.end) {
		const u8 *kind = take(&list, 1, &type);
		const u8 *host;
		unsigned int len;

		if (!kind || !vector(&list, 2, 1, U16_MAX, &name))
			return false;
		if (*kind)
			continue;
		len = name.end - name.pos;
		if (found || len > sizeof(buf))
			return false;
		host = take(&name, len, buf);
		if (!host || memchr(host, 0, len))
			return false;
		*matched = host_match(pat, host, len);
		found = true;
	}
	return found;
}

static bool tls_mt(const struct sk_buff *skb, struct xt_action_param *par)
{
	const struct xt_tls_info *info = par->matchinfo;
	struct tls_cursor c = { skb, par->thoff, skb->len };
	struct tls_cursor record, hello, suites, extensions, ext;
	struct tcphdr buf;
	const struct tcphdr *tcp;
	bool found = false, matched = false;
	u8 tmp[34];
	const u8 *p;

	if (par->fragoff || c.pos > c.end)
		return false;
	tcp = skb_header_pointer(skb, c.pos, sizeof(buf), &buf);
	if (!tcp || tcp->doff < 5 || tcp->doff * 4 > c.end - c.pos)
		return false;
	c.pos += tcp->doff * 4;
	p = take(&c, 3, tmp);
	if (!p || p[0] != 0x16 || p[1] != 3 ||
	    !vector(&c, 2, 4, 16384, &record))
		return false;
	p = take(&record, 1, tmp);
	if (!p || *p != 1 || !vector(&record, 3, 34, 16384, &hello) ||
	    !take(&hello, 34, tmp) || !vector(&hello, 1, 0, 32, NULL) ||
	    !vector(&hello, 2, 2, U16_MAX, &suites) ||
	    ((suites.end - suites.pos) & 1) ||
	    !vector(&hello, 1, 1, U8_MAX, NULL) ||
	    !vector(&hello, 2, 4, U16_MAX, &extensions) || hello.pos != hello.end)
		return false;

	while (extensions.pos < extensions.end) {
		p = take(&extensions, 2, tmp);
		if (!p || !vector(&extensions, 2, 0, U16_MAX, &ext))
			return false;
		if (get_unaligned_be16(p))
			continue;
		if (found || !server_name(ext, info->pattern, &matched))
			return false;
		found = true;
	}
	return found && (matched != info->invert);
}

static int tls_check(const struct xt_mtchk_param *par)
{
	const struct xt_tls_info *info = par->matchinfo;

	if (info->invert > 1 || !info->pattern[0] ||
	    !memchr(info->pattern, 0, sizeof(info->pattern)))
		return -EINVAL;
	return 0;
}

static struct xt_match tls_mt_reg __read_mostly = {
	.name = "tls",
	.family = NFPROTO_UNSPEC,
	.proto = IPPROTO_TCP,
	.match = tls_mt,
	.checkentry = tls_check,
	.matchsize = sizeof(struct xt_tls_info),
	.me = THIS_MODULE,
};

static int __init tls_mt_init(void)
{
	return xt_register_match(&tls_mt_reg);
}

static void __exit tls_mt_exit(void)
{
	xt_unregister_match(&tls_mt_reg);
}

module_init(tls_mt_init);
module_exit(tls_mt_exit);
MODULE_ALIAS("ipt_tls");
MODULE_ALIAS("ip6t_tls");
MODULE_LICENSE("GPL");
