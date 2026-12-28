// SPDX-License-Identifier: GPL-2.0
/*
 * F50L2G41XA support: pbs05 <27010143+pbs05@users.noreply.github.com>
 * Original ESMT authors:
 *	Chuanhong Guo <gch981213@gmail.com> - the main driver logic
 *	Martin Kurbanov <mmkurbanov@sberdevices.ru> - OOB layout
 */

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/mtd/spinand.h>
#include <linux/of.h>

#define SPINAND_MFR_ESMT_2C			0x2c

#define ESMT_F50L2G41XA_STATUS_ECC_MASK		GENMASK(6, 4)
#define ESMT_F50L2G41XA_STATUS_ECC_NO_BITFLIPS	(0 << 4)
#define ESMT_F50L2G41XA_STATUS_ECC_1TO3		(1 << 4)
#define ESMT_F50L2G41XA_STATUS_ECC_UNCOR		(2 << 4)
#define ESMT_F50L2G41XA_STATUS_ECC_4TO6		(3 << 4)
#define ESMT_F50L2G41XA_STATUS_ECC_7TO8		(5 << 4)

static SPINAND_OP_VARIANTS(read_cache_variants,
		SPINAND_PAGE_READ_FROM_CACHE_QUADIO_OP(0, 2, NULL, 0),
		SPINAND_PAGE_READ_FROM_CACHE_X4_OP(0, 1, NULL, 0),
		SPINAND_PAGE_READ_FROM_CACHE_DUALIO_OP(0, 1, NULL, 0),
		SPINAND_PAGE_READ_FROM_CACHE_X2_OP(0, 1, NULL, 0),
		SPINAND_PAGE_READ_FROM_CACHE_OP(true, 0, 1, NULL, 0),
		SPINAND_PAGE_READ_FROM_CACHE_OP(false, 0, 1, NULL, 0));

static SPINAND_OP_VARIANTS(write_cache_variants,
		SPINAND_PROG_LOAD_X4(true, 0, NULL, 0),
		SPINAND_PROG_LOAD(true, 0, NULL, 0));

static SPINAND_OP_VARIANTS(update_cache_variants,
		SPINAND_PROG_LOAD_X4(false, 0, NULL, 0),
		SPINAND_PROG_LOAD(false, 0, NULL, 0));

/*
 * Bytes 0..3 carry bad-block and BMT markers.
 * Bytes 4..63 carry user metadata.
 * The internal ECC engine owns bytes 64..127.
 */
static int f50l2g41xa_ooblayout_ecc(struct mtd_info *mtd, int section,
				    struct mtd_oob_region *region)
{
	if (section)
		return -ERANGE;

	region->offset = mtd->oobsize / 2;
	region->length = mtd->oobsize / 2;

	return 0;
}

static int f50l2g41xa_ooblayout_free(struct mtd_info *mtd, int section,
				     struct mtd_oob_region *region)
{
	if (section)
		return -ERANGE;

	region->offset = 4;
	region->length = (mtd->oobsize / 2) - 4;

	return 0;
}

static const struct mtd_ooblayout_ops f50l2g41xa_ooblayout = {
	.ecc = f50l2g41xa_ooblayout_ecc,
	.free = f50l2g41xa_ooblayout_free,
};

static int f50l2g41xa_ecc_get_status(struct spinand_device *spinand,
				     u8 status)
{
	switch (status & ESMT_F50L2G41XA_STATUS_ECC_MASK) {
	case ESMT_F50L2G41XA_STATUS_ECC_NO_BITFLIPS:
		return 0;
	case ESMT_F50L2G41XA_STATUS_ECC_1TO3:
		return 3;
	case ESMT_F50L2G41XA_STATUS_ECC_UNCOR:
		return -EBADMSG;
	case ESMT_F50L2G41XA_STATUS_ECC_4TO6:
		return 6;
	case ESMT_F50L2G41XA_STATUS_ECC_7TO8:
		return 8;
	default:
		return -EINVAL;
	}
}

static const struct spinand_info esmt_spinand_table[] = {
	SPINAND_INFO("F50L2G41XA", 0x24,
		     NAND_MEMORG(1, 2048, 128, 64, 2048, 40, 2, 1, 1),
		     NAND_ECCREQ(8, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     0,
		     SPINAND_ECCINFO(&f50l2g41xa_ooblayout,
				     f50l2g41xa_ecc_get_status)),
};

/* READ ID returns a dummy byte followed by the same ID as MT29F2G01ABAGD. */
static int esmt_spinand_detect(struct spinand_device *spinand)
{
	struct device_node *np = spinand->spimem->spi->dev.of_node;
	const u8 *id = spinand->id.data;
	int ret;

	if (id[1] != SPINAND_MFR_ESMT_2C ||
	    !of_device_is_compatible(np, "esmt,f50l2g41xa"))
		return 0;

	ret = spinand_match_and_init(spinand, esmt_spinand_table,
				     ARRAY_SIZE(esmt_spinand_table), id[2]);
	return ret ? ret : 1;
}

static const struct spinand_manufacturer_ops esmt_spinand_manuf_ops = {
	.detect = esmt_spinand_detect,
};

const struct spinand_manufacturer esmt_spinand_manufacturer = {
	.id = SPINAND_MFR_ESMT_2C,
	.name = "ESMT",
	.ops = &esmt_spinand_manuf_ops,
};
