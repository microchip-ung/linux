// SPDX-License-Identifier: GPL-2.0+

#include "fdma_api.h"

#include <linux/bits.h>
#include <linux/etherdevice.h>
#include <linux/types.h>

/* Add a DB to a DCB, providing a callback for getting the DB dataptr. */
static int __fdma_db_add(struct fdma *fdma, int dcb_idx, int db_idx, u64 status,
			 int (*cb)(struct fdma *fdma, int dcb_idx,
				   int db_idx, u64 *dataptr))
{
	struct fdma_db *db = fdma_db_get(fdma, dcb_idx, db_idx);

	db->status = status;

	return cb(fdma, dcb_idx, db_idx, &db->dataptr);
}

/* Add a DB to a DCB, using the callback set in the fdma_ops struct. */
int fdma_db_add(struct fdma *fdma, int dcb_idx, int db_idx, u64 status)
{
	return __fdma_db_add(fdma,
			     dcb_idx,
			     db_idx,
			     status,
			     fdma->ops.dataptr_cb);
}

/* Add a DCB with n_dbs DBs, where DB i gets status[i], with callbacks for
 * getting the DB dataptr and the DCB nextptr.
 */
int __fdma_dcb_add(struct fdma *fdma, int dcb_idx, u64 info,
		   const u64 *status, int n_dbs,
		   int (*dcb_cb)(struct fdma *fdma, int dcb_idx, u64 *nextptr),
		   int (*db_cb)(struct fdma *fdma, int dcb_idx, int db_idx,
				u64 *dataptr))
{
	struct fdma_dcb *dcb = fdma_dcb_get(fdma, dcb_idx);
	struct fdma_dcb *prev = fdma->last_dcb;
	u64 nextptr;
	int i, err;

	/* Per the FDMA datasheet, adding a DCB to an active channel takes
	 * three steps; the caller does step 3 (FDMA_CH_RELOAD) once the
	 * chain has been extended:
	 * 1) Write NEXT_PTR of the current last DCB with the LSB forced to
	 *    FDMA_DCB_INVALID_DATA, and flush that write.
	 * 2) Clear the LSB to complete the link.
	 */

	if (WARN_ON_ONCE(n_dbs < 1 || n_dbs > fdma->n_dbs))
		return -EINVAL;

	for (i = 0; i < n_dbs; i++) {
		err = __fdma_db_add(fdma, dcb_idx, i, status[i], db_cb);
		if (unlikely(err))
			return err;
	}

	if (n_dbs < fdma->n_dbs)
		fdma_db_get(fdma, dcb_idx, n_dbs)->status = 0;

	err = dcb_cb(fdma, dcb_idx, &nextptr);
	if (unlikely(err))
		return err;

	dcb->nextptr = FDMA_DCB_INVALID_DATA;
	dcb->info = info;

	/* Write NEXT_PTR of the current last DCB with the LSB forced to
	 * FDMA_DCB_INVALID_DATA, and flush that write.
	 */
	prev->nextptr = nextptr | FDMA_DCB_INVALID_DATA;
	dma_wmb();

	/* Clear the LSB to complete the link. */
	prev->nextptr = nextptr;

	fdma->last_dcb = dcb;

	return 0;
}
EXPORT_SYMBOL_GPL(__fdma_dcb_add);

/* Add a DCB, using the preset callbacks in the fdma_ops struct. */
int fdma_dcb_add(struct fdma *fdma, int dcb_idx, u64 info, u64 status)
{
	u64 db_status[FDMA_DB_MAX];
	int i;

	for (i = 0; i < fdma->n_dbs; i++)
		db_status[i] = status;

	return __fdma_dcb_add(fdma,
			      dcb_idx,
			      info,
			      db_status,
			      fdma->n_dbs,
			      fdma->ops.nextptr_cb,
			      fdma->ops.dataptr_cb);
}
EXPORT_SYMBOL_GPL(fdma_dcb_add);

/* Initialize the DCB's and DB's. */
int fdma_dcbs_init(struct fdma *fdma, u64 info, u64 status)
{
	int i, err;

	fdma->last_dcb = fdma->dcbs;
	fdma->db_index = 0;
	fdma->dcb_index = 0;

	for (i = 0; i < fdma->n_dcbs; i++) {
		err = fdma_dcb_add(fdma, i, info, status);
		if (err)
			return err;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(fdma_dcbs_init);

/* Allocate coherent DMA memory for FDMA. */
int fdma_alloc_coherent(struct device *dev, struct fdma *fdma)
{
	fdma->dcbs = dma_alloc_coherent(dev,
					fdma->size,
					&fdma->dma,
					GFP_KERNEL);
	if (!fdma->dcbs)
		return -ENOMEM;

	return 0;
}
EXPORT_SYMBOL_GPL(fdma_alloc_coherent);

/* Allocate physical memory for FDMA. */
int fdma_alloc_phys(struct fdma *fdma)
{
	fdma->dcbs = kzalloc(fdma->size, GFP_KERNEL);
	if (!fdma->dcbs)
		return -ENOMEM;

	fdma->dma = virt_to_phys(fdma->dcbs);

	return 0;
}
EXPORT_SYMBOL_GPL(fdma_alloc_phys);

/* Free coherent DMA memory. */
void fdma_free_coherent(struct device *dev, struct fdma *fdma)
{
	dma_free_coherent(dev, fdma->size, fdma->dcbs, fdma->dma);
}
EXPORT_SYMBOL_GPL(fdma_free_coherent);

/* Free virtual memory. */
void fdma_free_phys(struct fdma *fdma)
{
	kfree(fdma->dcbs);
}
EXPORT_SYMBOL_GPL(fdma_free_phys);

#if IS_ENABLED(CONFIG_FDMA_PCI)
int fdma_alloc_coherent_and_map(struct device *dev, struct fdma *fdma,
				struct fdma_pci_atu *atu)
{
	int err;

	err = fdma_alloc_coherent(dev, fdma);
	if (err)
		return err;

	fdma->atu_region = fdma_pci_atu_region_map(atu,
						   fdma->dma,
						   fdma->size);

	if (IS_ERR(fdma->atu_region)) {
		fdma_free_coherent(dev, fdma);
		return PTR_ERR(fdma->atu_region);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(fdma_alloc_coherent_and_map);

/* Free coherent DMA memory and unmap the memory in the ATU. */
void fdma_free_coherent_and_unmap(struct device *dev, struct fdma *fdma)
{
	fdma_free_coherent(dev, fdma);
	fdma_pci_atu_region_unmap(fdma->atu_region);
}
EXPORT_SYMBOL_GPL(fdma_free_coherent_and_unmap);
#endif

/* Get the size of the FDMA memory */
u32 fdma_get_size(struct fdma *fdma)
{
	return ALIGN(sizeof(struct fdma_dcb) * fdma->n_dcbs, PAGE_SIZE);
}
EXPORT_SYMBOL_GPL(fdma_get_size);

/* Get the size of the FDMA memory. This function is only applicable if the
 * dataptr addresses and DCB's are in contiguous memory.
 */
u32 fdma_get_size_contiguous(struct fdma *fdma)
{
	return ALIGN(fdma->n_dcbs * sizeof(struct fdma_dcb) +
		     fdma->n_dcbs * fdma->n_dbs * fdma->db_size,
		     PAGE_SIZE);
}
EXPORT_SYMBOL_GPL(fdma_get_size_contiguous);
