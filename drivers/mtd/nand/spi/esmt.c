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
#include <linux/slab.h>

#define SPINAND_MFR_ESMT_C8			0xc8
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

#define ESMT_OOB_SECTION_COUNT			4
#define ESMT_OOB_SECTION_SIZE(nand) \
	(nanddev_per_page_oobsize(nand) / ESMT_OOB_SECTION_COUNT)
#define ESMT_OOB_FREE_SIZE(nand) \
	(ESMT_OOB_SECTION_SIZE(nand) / 2)
#define ESMT_OOB_ECC_SIZE(nand) \
	(ESMT_OOB_SECTION_SIZE(nand) - ESMT_OOB_FREE_SIZE(nand))
#define ESMT_OOB_BBM_SIZE			2

static int f50l1g41lb_ooblayout_ecc(struct mtd_info *mtd, int section,
				    struct mtd_oob_region *region)
{
	struct nand_device *nand = mtd_to_nanddev(mtd);

	if (section >= ESMT_OOB_SECTION_COUNT)
		return -ERANGE;

	region->offset = section * ESMT_OOB_SECTION_SIZE(nand) +
			 ESMT_OOB_FREE_SIZE(nand);
	region->length = ESMT_OOB_ECC_SIZE(nand);

	return 0;
}

static int f50l1g41lb_ooblayout_free(struct mtd_info *mtd, int section,
				     struct mtd_oob_region *region)
{
	struct nand_device *nand = mtd_to_nanddev(mtd);

	if (section >= ESMT_OOB_SECTION_COUNT)
		return -ERANGE;

	/*
	 * Reserve space for bad blocks markers (section0) and
	 * reserved bytes (sections 1-3)
	 */
	region->offset = section * ESMT_OOB_SECTION_SIZE(nand) + 2;

	/* Use only 2 non-protected ECC bytes per each OOB section */
	region->length = 2;

	return 0;
}

static const struct mtd_ooblayout_ops f50l1g41lb_ooblayout = {
	.ecc = f50l1g41lb_ooblayout_ecc,
	.free = f50l1g41lb_ooblayout_free,
};

static const struct spinand_info esmt_c8_spinand_table[] = {
	SPINAND_INFO("F50L1G41LB",
		     0x01,
		     NAND_MEMORG(1, 2048, 64, 64, 1024, 20, 1, 1, 1),
		     NAND_ECCREQ(1, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     0,
		     SPINAND_ECCINFO(&f50l1g41lb_ooblayout, NULL)),
	SPINAND_INFO("F50D1G41LB",
		     0x11,
		     NAND_MEMORG(1, 2048, 64, 64, 1024, 20, 1, 1, 1),
		     NAND_ECCREQ(1, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     0,
		     SPINAND_ECCINFO(&f50l1g41lb_ooblayout, NULL)),
	SPINAND_INFO("F50D2G41KA",
		     0x51,
		     NAND_MEMORG(1, 2048, 128, 64, 2048, 40, 1, 1, 1),
		     NAND_ECCREQ(8, 512),
		     SPINAND_INFO_OP_VARIANTS(&read_cache_variants,
					      &write_cache_variants,
					      &update_cache_variants),
		     0,
		     SPINAND_ECCINFO(&f50l1g41lb_ooblayout, NULL)),
};

/* The 5.6 raw ID buffer only holds four bytes including the address
 * phase. Verify the full continuation code before claiming a shared
 * GigaDevice manufacturer ID.
 */
static int esmt_c8_detect(struct spinand_device *spinand)
{
	const u8 *raw = spinand->id.data;
	struct spi_mem_op op = SPI_MEM_OP(SPI_MEM_OP_CMD(0x9f, 1),
					   SPI_MEM_OP_ADDR(1, 0, 1),
					   SPI_MEM_OP_NO_DUMMY,
					   SPI_MEM_OP_DATA_IN(5, NULL, 1));
	u8 *id;
	int ret;

	if (raw[1] != SPINAND_MFR_ESMT_C8 || raw[3] != 0x7f ||
	    (raw[2] != 0x01 && raw[2] != 0x11 && raw[2] != 0x51))
		return 0;

	id = kmalloc(op.data.nbytes, GFP_KERNEL);
	if (!id)
		return -ENOMEM;
	op.data.buf.in = id;
	ret = spi_mem_exec_op(spinand->spimem, &op);
	if (!ret && id[0] == raw[1] && id[1] == raw[2] &&
	    id[2] == 0x7f && id[3] == 0x7f && (id[1] == 0x11 || id[4] == 0x7f)) {
		ret = spinand_match_and_init(spinand, esmt_c8_spinand_table,
					     ARRAY_SIZE(esmt_c8_spinand_table), id[1]);
		if (!ret)
			ret = 1;
	}
	kfree(id);
	return ret;
}

static const struct spinand_manufacturer_ops esmt_c8_ops = {
	.detect = esmt_c8_detect,
};

const struct spinand_manufacturer esmt_c8_spinand_manufacturer = {
	.id = SPINAND_MFR_ESMT_C8,
	.name = "ESMT",
	.ops = &esmt_c8_ops,
};
