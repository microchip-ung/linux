// SPDX-License-Identifier: GPL-2.0+

#include <linux/bpf.h>
#include <linux/filter.h>
#include <net/page_pool/helpers.h>

#include "lan966x_main.h"

static inline int lan966x_fdma_tx_dataptr_cb(struct fdma *fdma, int dcb, int db,
					     u64 *dataptr)
{
	struct lan966x *lan966x = (struct lan966x *)fdma->priv;
	struct lan966x_tx_dcb_buf *dcb_buf = &lan966x->tx.dcbs_buf[dcb];

	switch (db) {
	case 0:
		*dataptr = dcb_buf->dma_addr;
		break;
	case 1:
		*dataptr = dcb_buf->frag_dma_addr;
		break;
	default:
		*dataptr = lan966x->tx.fcs_pad_dma;
		break;
	}

	return 0;
}

static inline int lan966x_fdma_xdp_tx_dataptr_cb(struct fdma *fdma, int dcb,
						 int db, u64 *dataptr)
{
	struct lan966x *lan966x = (struct lan966x *)fdma->priv;

	switch (db) {
	case 0:
		*dataptr = lan966x->tx.dcbs_buf[dcb].dma_addr;
		break;
	default:
		*dataptr = lan966x->tx.fcs_pad_dma;
		break;
	}

	return 0;
}

static inline int lan966x_fdma_rx_dataptr_cb(struct fdma *fdma, int dcb, int db,
					     u64 *dataptr)
{
	struct lan966x *lan966x = (struct lan966x *)fdma->priv;
	struct lan966x_rx *rx = &lan966x->rx;
	struct page *page;

	page = page_pool_dev_alloc_pages(rx->page_pool);
	if (unlikely(!page))
		return -ENOMEM;

	rx->page[dcb][db] = page;
	*dataptr = page_pool_get_dma_addr(page) + XDP_PACKET_HEADROOM;

	return 0;
}

static void lan966x_fdma_intr_db_set(struct lan966x *lan966x, u32 mask,
				     bool ena)
{
	unsigned long flags;
	u32 val;

	spin_lock_irqsave(&lan966x->fdma_intr_lock, flags);
	val = lan_rd(lan966x, FDMA_INTR_DB_ENA);
	val = FDMA_INTR_DB_ENA_INTR_DB_ENA_GET(val);
	val = ena ? val | mask : val & ~mask;
	lan_wr(FDMA_INTR_DB_ENA_INTR_DB_ENA_SET(val),
	       lan966x,
	       FDMA_INTR_DB_ENA);
	spin_unlock_irqrestore(&lan966x->fdma_intr_lock, flags);
}

void lan966x_fdma_llp_configure(struct lan966x *lan966x, u64 addr,
				u8 channel_id)
{
	lan_wr(lower_32_bits(addr), lan966x, FDMA_DCB_LLP(channel_id));
	lan_wr(upper_32_bits(addr), lan966x, FDMA_DCB_LLP1(channel_id));
}

static int lan966x_fdma_channel_active(struct lan966x *lan966x)
{
	return lan_rd(lan966x, FDMA_CH_ACTIVE);
}

static void lan966x_fdma_rx_free_pages(struct lan966x_rx *rx)
{
	struct fdma *fdma = rx->fdma;
	int i, j;

	for (i = 0; i < fdma->n_dcbs; ++i) {
		for (j = 0; j < fdma->n_dbs; ++j) {
			if (rx->page[i][j])
				page_pool_put_full_page(rx->page_pool,
							rx->page[i][j], false);
		}
	}
}

static void lan966x_fdma_rx_free_page(struct lan966x_rx *rx)
{
	struct fdma *fdma = rx->fdma;
	struct page *page;

	page = rx->page[fdma->dcb_index][fdma->db_index];
	if (unlikely(!page))
		return;

	page_pool_recycle_direct(rx->page_pool, page);
}

static void lan966x_fdma_rx_drop_partial(struct lan966x_rx *rx)
{
	struct fdma *fdma = rx->fdma;
	int i;

	if (rx->skb) {
		dev_kfree_skb_any(rx->skb);
		rx->skb = NULL;
	}
	rx->skb_drop = false;

	for (i = 0; i < fdma->db_index; i++)
		rx->page[fdma->dcb_index][i] = NULL;
}

static bool lan966x_fdma_rx_multi_db(struct lan966x_rx *rx, u32 buf_len,
				     u32 max_frame)
{
	return buf_len && max_frame > buf_len &&
	       !lan966x_xdp_present(rx->lan966x);
}

/* Choose the RX data block layout for frames of up to max_frame bytes.
 * With rx->buf_len below max_frame and no XDP program, a frame is
 * received into up to FDMA_RX_DCB_MAX_DBS blocks of rx->buf_len bytes,
 * each leaving room for the XDP headroom and skb_shared_info, with
 * datal a multiple of 128 bytes. Otherwise one block, the frame size
 * rounded up to whole pages, takes the frame.
 */
static void lan966x_fdma_rx_set_block_layout(struct lan966x_rx *rx,
					     u32 max_frame)
{
	u32 room = XDP_PACKET_HEADROOM +
		   SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	struct fdma *fdma = rx->fdma;

	rx->max_mtu = max_frame;

	if (lan966x_fdma_rx_multi_db(rx, rx->buf_len, max_frame)) {
		rx->page_order = get_order(rx->buf_len);
		fdma->db_size = PAGE_SIZE << rx->page_order;
		fdma->datal = round_down(fdma->db_size - room, 128);
		fdma->n_dbs = min_t(u32, FDMA_RX_DCB_MAX_DBS,
				    DIV_ROUND_UP(max_frame - room, fdma->datal));
	} else {
		rx->page_order = round_up(max_frame, PAGE_SIZE) / PAGE_SIZE - 1;
		fdma->db_size = PAGE_SIZE << rx->page_order;
		fdma->datal = fdma->db_size;
		fdma->n_dbs = 1;
	}
}

static int lan966x_fdma_rx_alloc_page_pool(struct lan966x_rx *rx)
{
	struct lan966x *lan966x = rx->lan966x;
	struct page_pool_params pp_params = {
		.order = rx->page_order,
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.pool_size = rx->fdma->n_dcbs * rx->fdma->n_dbs,
		.nid = NUMA_NO_NODE,
		.dev = lan966x->dev,
		.dma_dir = DMA_FROM_DEVICE,
		.offset = XDP_PACKET_HEADROOM,
		.max_len = min_t(u32, rx->fdma->datal,
				 rx->max_mtu -
				 SKB_DATA_ALIGN(sizeof(struct skb_shared_info)) -
				 XDP_PACKET_HEADROOM),
	};

	if (lan966x_xdp_present(lan966x))
		pp_params.dma_dir = DMA_BIDIRECTIONAL;

	rx->page_pool = page_pool_create(&pp_params);
	if (unlikely(IS_ERR(rx->page_pool)))
		return PTR_ERR(rx->page_pool);

	for (int i = 0; i < lan966x->num_phys_ports; ++i) {
		struct lan966x_port *port;

		if (!lan966x->ports[i])
			continue;

		port = lan966x->ports[i];
		xdp_rxq_info_unreg_mem_model(&port->xdp_rxq);
		xdp_rxq_info_reg_mem_model(&port->xdp_rxq, MEM_TYPE_PAGE_POOL,
					   rx->page_pool);
	}

	return PTR_ERR_OR_ZERO(rx->page_pool);
}

static int lan966x_fdma_rx_alloc(struct lan966x_rx *rx)
{
	struct lan966x *lan966x = rx->lan966x;
	struct fdma *fdma = rx->fdma;
	int err;

	if (lan966x_fdma_rx_alloc_page_pool(rx))
		return PTR_ERR(rx->page_pool);

	err = fdma_alloc_coherent(lan966x->dev, fdma);
	if (err) {
		page_pool_destroy(rx->page_pool);
		return err;
	}

	fdma_dcbs_init(fdma,
		       FDMA_DCB_INFO_DATAL(fdma->datal),
		       FDMA_DCB_STATUS_INTR);

	lan966x_fdma_llp_configure(lan966x, fdma->dma, fdma->channel_id);

	return 0;
}

void lan966x_fdma_rx_start(struct lan966x_rx *rx)
{
	struct lan966x *lan966x = rx->lan966x;
	struct fdma *fdma = rx->fdma;

	lan_wr(FDMA_CH_CFG_CH_DCB_DB_CNT_SET(fdma->n_dbs) |
	       FDMA_CH_CFG_CH_INTR_DB_EOF_ONLY_SET(1) |
	       FDMA_CH_CFG_CH_INJ_PORT_SET(0) |
	       FDMA_CH_CFG_CH_MEM_SET(1),
	       lan966x, FDMA_CH_CFG(fdma->channel_id));

	/* Start fdma */
	lan_rmw(FDMA_PORT_CTRL_XTR_STOP_SET(0),
		FDMA_PORT_CTRL_XTR_STOP,
		lan966x, FDMA_PORT_CTRL(0));

	/* Enable interrupts */
	lan966x_fdma_intr_db_set(lan966x, BIT(fdma->channel_id), true);

	/* Activate the channel */
	lan_rmw(FDMA_CH_ACTIVATE_CH_ACTIVATE_SET(BIT(fdma->channel_id)),
		FDMA_CH_ACTIVATE_CH_ACTIVATE,
		lan966x, FDMA_CH_ACTIVATE);
}

void lan966x_fdma_rx_disable(struct lan966x_rx *rx)
{
	struct lan966x *lan966x = rx->lan966x;
	struct fdma *fdma = rx->fdma;
	u32 val;

	/* Disable the channel */
	lan_rmw(FDMA_CH_DISABLE_CH_DISABLE_SET(BIT(fdma->channel_id)),
		FDMA_CH_DISABLE_CH_DISABLE,
		lan966x, FDMA_CH_DISABLE);

	readx_poll_timeout_atomic(lan966x_fdma_channel_active, lan966x,
				  val, !(val & BIT(fdma->channel_id)),
				  READL_SLEEP_US, READL_TIMEOUT_US);

	lan_rmw(FDMA_CH_DB_DISCARD_DB_DISCARD_SET(BIT(fdma->channel_id)),
		FDMA_CH_DB_DISCARD_DB_DISCARD,
		lan966x, FDMA_CH_DB_DISCARD);
}

void lan966x_fdma_rx_reload(struct lan966x_rx *rx)
{
	struct lan966x *lan966x = rx->lan966x;

	lan_wr(FDMA_CH_RELOAD_CH_RELOAD_SET(BIT(rx->fdma->channel_id)),
	       lan966x, FDMA_CH_RELOAD);
}

static int lan966x_fdma_tx_alloc(struct lan966x_tx *tx)
{
	struct lan966x *lan966x = tx->lan966x;
	struct fdma *fdma = tx->fdma;
	void *fcs_pad;
	int err;

	fcs_pad = dmam_alloc_coherent(lan966x->dev,
				      ETH_ZLEN + ETH_FCS_LEN,
				      &tx->fcs_pad_dma,
				      GFP_KERNEL);
	if (!fcs_pad)
		return -ENOMEM;

	tx->head = dmam_alloc_coherent(lan966x->dev,
				       fdma->n_dcbs * FDMA_TX_HEAD_SZ,
				       &tx->head_dma,
				       GFP_KERNEL);
	if (!tx->head)
		return -ENOMEM;

	tx->dcbs_buf = kcalloc(fdma->n_dcbs, sizeof(struct lan966x_tx_dcb_buf),
			       GFP_KERNEL);
	if (!tx->dcbs_buf)
		return -ENOMEM;

	err = fdma_alloc_coherent(lan966x->dev, fdma);
	if (err)
		goto out;

	fdma_dcbs_init(fdma, 0, 0);

	tx->next_to_clean = 0;

	lan966x_fdma_llp_configure(lan966x, fdma->dma, fdma->channel_id);

	return 0;

out:
	kfree(tx->dcbs_buf);
	return -ENOMEM;
}

static void lan966x_fdma_tx_free(struct lan966x_tx *tx)
{
	struct lan966x *lan966x = tx->lan966x;

	kfree(tx->dcbs_buf);
	fdma_free_coherent(lan966x->dev, tx->fdma);
}

void lan966x_fdma_tx_activate(struct lan966x_tx *tx)
{
	struct lan966x *lan966x = tx->lan966x;
	struct fdma *fdma = tx->fdma;

	lan_wr(FDMA_CH_CFG_CH_DCB_DB_CNT_SET(fdma->n_dbs) |
	       FDMA_CH_CFG_CH_INTR_DB_EOF_ONLY_SET(1) |
	       FDMA_CH_CFG_CH_INJ_PORT_SET(0) |
	       FDMA_CH_CFG_CH_MEM_SET(1),
	       lan966x, FDMA_CH_CFG(fdma->channel_id));

	/* Start fdma */
	lan_rmw(FDMA_PORT_CTRL_INJ_STOP_SET(0),
		FDMA_PORT_CTRL_INJ_STOP,
		lan966x, FDMA_PORT_CTRL(0));

	/* Enable interrupts */
	lan966x_fdma_intr_db_set(lan966x, BIT(fdma->channel_id), true);

	/* Activate the channel */
	lan_rmw(FDMA_CH_ACTIVATE_CH_ACTIVATE_SET(BIT(fdma->channel_id)),
		FDMA_CH_ACTIVATE_CH_ACTIVATE,
		lan966x, FDMA_CH_ACTIVATE);
}

void lan966x_fdma_tx_disable(struct lan966x_tx *tx)
{
	struct lan966x *lan966x = tx->lan966x;
	struct fdma *fdma = tx->fdma;
	u32 val;

	/* Disable the channel */
	lan_rmw(FDMA_CH_DISABLE_CH_DISABLE_SET(BIT(fdma->channel_id)),
		FDMA_CH_DISABLE_CH_DISABLE,
		lan966x, FDMA_CH_DISABLE);

	readx_poll_timeout_atomic(lan966x_fdma_channel_active, lan966x,
				  val, !(val & BIT(fdma->channel_id)),
				  READL_SLEEP_US, READL_TIMEOUT_US);

	lan_rmw(FDMA_CH_DB_DISCARD_DB_DISCARD_SET(BIT(fdma->channel_id)),
		FDMA_CH_DB_DISCARD_DB_DISCARD,
		lan966x, FDMA_CH_DB_DISCARD);

	tx->activated = false;
}

void lan966x_fdma_tx_reload(struct lan966x_tx *tx)
{
	struct lan966x *lan966x = tx->lan966x;

	/* Write the registers to reload the channel */
	lan_wr(FDMA_CH_RELOAD_CH_RELOAD_SET(BIT(tx->fdma->channel_id)),
	       lan966x, FDMA_CH_RELOAD);
}

void lan966x_fdma_wakeup_netdev(struct lan966x *lan966x)
{
	struct lan966x_port *port;
	int i;

	for (i = 0; i < lan966x->num_phys_ports; ++i) {
		port = lan966x->ports[i];
		if (!port)
			continue;

		if (netif_queue_stopped(port->dev))
			netif_wake_queue(port->dev);
	}
}

void lan966x_fdma_stop_netdev(struct lan966x *lan966x)
{
	struct lan966x_port *port;
	int i;

	for (i = 0; i < lan966x->num_phys_ports; ++i) {
		port = lan966x->ports[i];
		if (!port)
			continue;

		netif_stop_queue(port->dev);
	}
}

static bool lan966x_fdma_tx_dcb_done(struct fdma *fdma, int dcb_idx,
				     int n_dbs)
{
	struct fdma_dcb *dcb = fdma_dcb_get(fdma, dcb_idx);

	for (int i = 0; i < n_dbs; i++) {
		if (!fdma_db_is_done(&dcb->db[i]))
			return false;
	}

	return true;
}

static int lan966x_fdma_tx_clear_buf(struct lan966x *lan966x, int weight,
				     bool *pending)
{
	struct lan966x_tx *tx = &lan966x->tx;
	struct lan966x_rx *rx = &lan966x->rx;
	struct lan966x_tx_dcb_buf *dcb_buf;
	struct fdma *fdma = tx->fdma;
	struct xdp_frame_bulk bq;
	bool clear = false;
	int done = 0;

	xdp_frame_bulk_init(&bq);

	spin_lock(&lan966x->tx_lock);
	for (;;) {
		dcb_buf = &tx->dcbs_buf[tx->next_to_clean];

		if (!dcb_buf->used)
			break;

		if (!lan966x_fdma_tx_dcb_done(fdma,
					      tx->next_to_clean,
					      dcb_buf->n_dbs))
			break;

		if (!weight && !dcb_buf->use_skb)
			break;

		tx->next_to_clean++;
		tx->next_to_clean &= fdma->n_dcbs - 1;

		dcb_buf->dev->stats.tx_packets++;
		dcb_buf->dev->stats.tx_bytes += dcb_buf->len;

		dcb_buf->used = false;
		if (dcb_buf->use_skb) {
			if (dcb_buf->head_mapped)
				dma_unmap_single(lan966x->dev,
						 dcb_buf->dma_addr,
						 dcb_buf->map_len,
						 DMA_TO_DEVICE);

			if (dcb_buf->frag_len)
				dma_unmap_page(lan966x->dev,
					       dcb_buf->frag_dma_addr,
					       dcb_buf->frag_len,
					       DMA_TO_DEVICE);

			if (!dcb_buf->ptp)
				napi_consume_skb(dcb_buf->data.skb, weight);
		} else {
			if (dcb_buf->xdp_ndo)
				dma_unmap_single(lan966x->dev,
						 dcb_buf->dma_addr,
						 dcb_buf->map_len,
						 DMA_TO_DEVICE);

			if (dcb_buf->xdp_ndo)
				xdp_return_frame_bulk(dcb_buf->data.xdpf, &bq);
			else
				page_pool_put_full_page(rx->page_pool,
							dcb_buf->data.page,
							false);
		}

		clear = true;
		done++;
	}

	xdp_flush_frame_bulk(&bq);

	if (clear)
		lan966x_fdma_wakeup_netdev(lan966x);

	*pending = tx->dcbs_buf[tx->next_to_clean].used && !tx->last_intr;

	spin_unlock(&lan966x->tx_lock);

	return done;
}

static int lan966x_fdma_rx_check_frame(struct lan966x_rx *rx, u32 *offset,
				       u32 *len, u64 *src_port, u64 *timestamp)
{
	struct lan966x *lan966x = rx->lan966x;
	struct fdma *fdma = rx->fdma;
	struct lan966x_port *port;
	struct page *page;
	void *ifh;

	page = rx->page[fdma->dcb_index][fdma->db_index];
	if (unlikely(!page))
		return FDMA_ERROR;

	dma_sync_single_for_cpu(lan966x->dev,
				page_pool_get_dma_addr(page) + XDP_PACKET_HEADROOM,
				*len,
				DMA_FROM_DEVICE);

	ifh = page_address(page) + XDP_PACKET_HEADROOM;
	lan966x_ifh_get_src_port(ifh, src_port);
	if (WARN_ON(*src_port >= lan966x->num_phys_ports))
		return FDMA_ERROR;

	lan966x_ifh_get_timestamp(ifh, timestamp);

	*offset = XDP_PACKET_HEADROOM + IFH_LEN_BYTES;
	*len -= IFH_LEN_BYTES + ETH_FCS_LEN;

	port = lan966x->ports[*src_port];
	if (!lan966x_xdp_port_present(port))
		return FDMA_PASS;

	return lan966x_xdp_run(port, page, offset, len);
}

static __always_inline struct sk_buff *
lan966x_fdma_rx_skb_finish(struct lan966x_rx *rx, struct sk_buff *skb,
			   u64 src_port, u64 timestamp)
{
	struct lan966x *lan966x = rx->lan966x;

	skb->dev = lan966x->ports[src_port]->dev;

	lan966x_ptp_rxtstamp(lan966x, skb, src_port, timestamp);
	skb->protocol = eth_type_trans(skb, skb->dev);

	if (lan966x->bridge_mask & BIT(src_port)) {
		skb->offload_fwd_mark = 1;

		skb_reset_network_header(skb);
		if (!__lan966x_hw_offload(lan966x, src_port, &skb)) {
			if (unlikely(!skb)) {
				lan966x->ports[src_port]->dev->stats.rx_dropped++;
				return NULL;
			}

			skb->offload_fwd_mark = 0;
		}
	}

	skb->dev->stats.rx_bytes += skb->len;
	skb->dev->stats.rx_packets++;

	return skb;
}

static struct sk_buff *lan966x_fdma_rx_get_frame(struct lan966x_rx *rx,
						 u64 src_port, u64 timestamp,
						 u32 offset, u32 len, u32 sync_len)
{
	struct lan966x *lan966x = rx->lan966x;
	struct fdma *fdma = rx->fdma;
	struct sk_buff *skb;
	struct page *page;

	page = rx->page[fdma->dcb_index][fdma->db_index];

	if (len <= FDMA_RX_COPYBREAK &&
	    page_pool_get_dma_dir(rx->page_pool) == DMA_FROM_DEVICE) {
		skb = napi_alloc_skb(&lan966x->napi, len);
		if (unlikely(!skb))
			goto free_page;

		skb_put_data(skb, page_address(page) + offset, len);
		page_pool_put_page(rx->page_pool, page, sync_len, true);
	} else {
		skb = napi_build_skb(page_address(page), fdma->db_size);
		if (unlikely(!skb))
			goto free_page;

		skb_mark_for_recycle(skb);

		skb_reserve(skb, offset);
		skb_put(skb, len);
	}

	return lan966x_fdma_rx_skb_finish(rx, skb, src_port, timestamp);

free_page:
	page_pool_recycle_direct(rx->page_pool, page);

	return NULL;
}

static void lan966x_fdma_rx_advance(struct fdma *fdma)
{
	fdma_db_advance(fdma);
	if (!fdma_dcb_is_reusable(fdma)) {
		fdma_db_reset(fdma);
		fdma_dcb_advance(fdma);
	}
}

static noinline struct sk_buff *lan966x_fdma_rx_multi(struct lan966x_rx *rx,
						      u64 status, u32 len)
{
	struct lan966x *lan966x = rx->lan966x;
	struct fdma *fdma = rx->fdma;
	struct sk_buff *skb;
	struct page *page;
	u32 fcs = 0;
	void *ifh;

	page = rx->page[fdma->dcb_index][fdma->db_index];
	if (unlikely(!page))
		return NULL;

	dma_sync_single_for_cpu(lan966x->dev,
				page_pool_get_dma_addr(page) + XDP_PACKET_HEADROOM,
				len,
				DMA_FROM_DEVICE);

	if (status & FDMA_DCB_STATUS_SOF) {
		if (rx->skb) {
			dev_kfree_skb_any(rx->skb);
			rx->skb = NULL;
		}
		rx->skb_drop = false;

		ifh = page_address(page) + XDP_PACKET_HEADROOM;
		lan966x_ifh_get_src_port(ifh, &rx->skb_src_port);
		lan966x_ifh_get_timestamp(ifh, &rx->skb_timestamp);
		if (unlikely(len <= IFH_LEN_BYTES ||
			     rx->skb_src_port >= lan966x->num_phys_ports ||
			     !lan966x->ports[rx->skb_src_port]))
			goto drop;

		skb = napi_build_skb(page_address(page), fdma->db_size);
		if (unlikely(!skb))
			goto drop;

		skb_mark_for_recycle(skb);
		skb_reserve(skb, XDP_PACKET_HEADROOM + IFH_LEN_BYTES);
		skb_put(skb, len - IFH_LEN_BYTES);
		skb->dev = lan966x->ports[rx->skb_src_port]->dev;
		rx->skb = skb;

		if (status & FDMA_DCB_STATUS_EOF)
			fcs = ETH_FCS_LEN;
	} else if (rx->skb) {
		if (status & FDMA_DCB_STATUS_EOF)
			fcs = ETH_FCS_LEN;

		if (len > fcs) {
			skb_add_rx_frag(rx->skb,
					skb_shinfo(rx->skb)->nr_frags,
					page,
					XDP_PACKET_HEADROOM,
					len - fcs,
					fdma->db_size);
			fcs = 0;
		} else {
			page_pool_recycle_direct(rx->page_pool, page);
			fcs -= len;
		}
	} else {
		goto drop;
	}

	if (!(status & FDMA_DCB_STATUS_EOF))
		return NULL;

	skb = rx->skb;
	rx->skb = NULL;

	if (unlikely(fcs) && unlikely(pskb_trim(skb, skb->len - fcs))) {
		dev_kfree_skb_any(skb);
		return NULL;
	}

	return lan966x_fdma_rx_skb_finish(rx, skb, rx->skb_src_port,
					  rx->skb_timestamp);

drop:
	page_pool_recycle_direct(rx->page_pool, page);
	if (rx->skb) {
		dev_kfree_skb_any(rx->skb);
		rx->skb = NULL;
	}
	rx->skb_drop = !(status & FDMA_DCB_STATUS_EOF);

	return NULL;
}

int lan966x_fdma_napi_poll(struct napi_struct *napi, int weight)
{
	struct lan966x *lan966x = container_of(napi, struct lan966x, napi);
	struct lan966x_rx *rx = &lan966x->rx;
	int dcb_reload, old_dcb, counter = 0;
	struct fdma *fdma = rx->fdma;
	u32 offset, len, sync_len;
	bool redirect = false;
	struct sk_buff *skb;
	u64 timestamp;
	u64 src_port;
	u64 status;

	dcb_reload = fdma->dcb_index;

	/* Get all received skb */
	while (counter < weight) {
		status = fdma_db_next_get(fdma)->status;
		if (!(status & FDMA_DCB_STATUS_DONE))
			break;

		len = FDMA_DCB_STATUS_BLOCKL(status);

		if (unlikely(rx->skb || rx->skb_drop ||
			     !(status & FDMA_DCB_STATUS_EOF))) {
			if (status & FDMA_DCB_STATUS_EOF)
				counter++;
			skb = lan966x_fdma_rx_multi(rx, status, len);
			lan966x_fdma_rx_advance(fdma);
			if (skb)
				napi_gro_receive(&lan966x->napi, skb);
			continue;
		}

		sync_len = len;
		counter++;

		switch (lan966x_fdma_rx_check_frame(rx, &offset, &len,
						    &src_port, &timestamp)) {
		case FDMA_PASS:
			break;
		case FDMA_ERROR:
			lan966x_fdma_rx_free_page(rx);
			lan966x_fdma_rx_advance(fdma);
			goto allocate_new;
		case FDMA_REDIRECT:
			redirect = true;
			fallthrough;
		case FDMA_TX:
			lan966x_fdma_rx_advance(fdma);
			continue;
		case FDMA_DROP:
			lan966x_fdma_rx_free_page(rx);
			lan966x_fdma_rx_advance(fdma);
			continue;
		}

		skb = lan966x_fdma_rx_get_frame(rx, src_port, timestamp,
						offset, len, sync_len);
		lan966x_fdma_rx_advance(fdma);
		if (!skb)
			goto allocate_new;

		napi_gro_receive(&lan966x->napi, skb);
	}

allocate_new:
	/* Allocate new pages and map them */
	if (dcb_reload != fdma->dcb_index) {
		while (dcb_reload != fdma->dcb_index) {
			old_dcb = dcb_reload;
			dcb_reload++;
			dcb_reload &= fdma->n_dcbs - 1;

			fdma_dcb_add(fdma,
				     old_dcb,
				     FDMA_DCB_INFO_DATAL(fdma->datal),
				     FDMA_DCB_STATUS_INTR);
		}

		lan966x_fdma_rx_reload(rx);
	}

	if (redirect)
		xdp_do_flush();

	if (counter < weight && napi_complete_done(napi, counter))
		lan966x_fdma_intr_db_set(lan966x, BIT(FDMA_XTR_CHANNEL), true);

	return counter;
}

int lan966x_fdma_tx_napi_poll(struct napi_struct *napi, int weight)
{
	struct lan966x *lan966x = container_of(napi, struct lan966x, napi_tx);
	bool pending;
	int done;

	done = lan966x_fdma_tx_clear_buf(lan966x, weight, &pending);

	if (weight && napi_complete_done(napi, done)) {
		lan966x_fdma_intr_db_set(lan966x, BIT(FDMA_INJ_CHANNEL), true);
		if (pending)
			lan966x_fdma_tx_kick(lan966x);
	}

	return 0;
}

static enum hrtimer_restart lan966x_fdma_tx_timer(struct hrtimer *timer)
{
	struct lan966x *lan966x = container_of(timer, struct lan966x, tx.timer);

	napi_schedule(&lan966x->napi_tx);

	return HRTIMER_NORESTART;
}

void lan966x_fdma_tx_kick(struct lan966x *lan966x)
{
	hrtimer_start(&lan966x->tx.timer,
		      us_to_ktime(FDMA_TX_TIMER_US),
		      HRTIMER_MODE_REL);
}

irqreturn_t lan966x_fdma_irq_handler(int irq, void *args)
{
	struct lan966x *lan966x = args;
	u32 db, err, err_type;

	db = lan_rd(lan966x, FDMA_INTR_DB);
	err = lan_rd(lan966x, FDMA_INTR_ERR);

	if (db && lan966x->fdma_tx_napi) {
		lan966x_fdma_intr_db_set(lan966x, db, false);
		lan_wr(db, lan966x, FDMA_INTR_DB);

		if (db & BIT(FDMA_XTR_CHANNEL))
			napi_schedule(&lan966x->napi);
		if (db & BIT(FDMA_INJ_CHANNEL))
			napi_schedule(&lan966x->napi_tx);
	} else if (db) {
		lan_wr(0, lan966x, FDMA_INTR_DB_ENA);
		lan_wr(db, lan966x, FDMA_INTR_DB);

		napi_schedule(&lan966x->napi);
	}

	if (err) {
		err_type = lan_rd(lan966x, FDMA_ERRORS);

		WARN(1, "Unexpected error: %d, error_type: %d\n", err, err_type);

		lan_wr(err, lan966x, FDMA_INTR_ERR);
		lan_wr(err_type, lan966x, FDMA_ERRORS);
	}

	return IRQ_HANDLED;
}

static int lan966x_fdma_get_next_dcb(struct lan966x_tx *tx)
{
	int i = tx->fdma->dcb_index;

	if (tx->dcbs_buf[i].used ||
	    fdma_is_last(tx->fdma, &tx->fdma->dcbs[i]))
		return -1;

	return i;
}

void lan966x_fdma_tx_start(struct lan966x_tx *tx)
{
	struct lan966x *lan966x = tx->lan966x;

	if (likely(lan966x->tx.activated)) {
		lan966x_fdma_tx_reload(tx);
	} else {
		/* Because it is first time, then just activate */
		lan966x->tx.activated = true;
		lan966x_fdma_tx_activate(tx);
	}
}

int lan966x_fdma_xmit_xdpf(struct lan966x_port *port, void *ptr, u32 offset,
			   u32 len)
{
	struct lan966x *lan966x = port->lan966x;
	struct lan966x_tx_dcb_buf *next_dcb_buf;
	struct lan966x_tx *tx = &lan966x->tx;
	u32 pad_len = ETH_FCS_LEN;
	struct xdp_frame *xdpf;
	dma_addr_t dma_addr;
	struct page *page;
	int next_to_use;
	u64 status[2];
	__be32 *ifh;
	int ret = 0;

	spin_lock(&lan966x->tx_lock);

	/* Get next index */
	next_to_use = lan966x_fdma_get_next_dcb(tx);
	if (next_to_use < 0) {
		netif_stop_queue(port->dev);
		ret = NETDEV_TX_BUSY;
		goto out;
	}

	/* Get the next buffer */
	next_dcb_buf = &tx->dcbs_buf[next_to_use];

	/* Generate new IFH */
	if (!len) {
		xdpf = ptr;

		if (xdpf->headroom < IFH_LEN_BYTES) {
			ret = -EINVAL;
			goto out;
		}

		ifh = xdpf->data - IFH_LEN_BYTES;
		memset(ifh, 0x0, sizeof(__be32) * IFH_LEN);
		lan966x_ifh_set_bypass(ifh, 1);
		lan966x_ifh_set_port(ifh, BIT_ULL(port->chip_port));

		dma_addr = dma_map_single(lan966x->dev,
					  xdpf->data - IFH_LEN_BYTES,
					  xdpf->len + IFH_LEN_BYTES,
					  DMA_TO_DEVICE);
		if (dma_mapping_error(lan966x->dev, dma_addr)) {
			ret = -ENOMEM;
			goto out;
		}

		next_dcb_buf->data.xdpf = xdpf;
		next_dcb_buf->map_len = xdpf->len + IFH_LEN_BYTES;
	} else {
		page = ptr;

		offset -= IFH_LEN_BYTES;
		ifh = page_address(page) + offset;
		memset(ifh, 0x0, sizeof(__be32) * IFH_LEN);
		lan966x_ifh_set_bypass(ifh, 1);
		lan966x_ifh_set_port(ifh, BIT_ULL(port->chip_port));

		dma_addr = page_pool_get_dma_addr(page) + offset;
		dma_sync_single_for_device(lan966x->dev, dma_addr,
					   len + IFH_LEN_BYTES,
					   DMA_TO_DEVICE);

		next_dcb_buf->data.page = page;
		next_dcb_buf->map_len = len + IFH_LEN_BYTES;
	}

	if (next_dcb_buf->map_len < IFH_LEN_BYTES + ETH_ZLEN)
		pad_len += IFH_LEN_BYTES + ETH_ZLEN - next_dcb_buf->map_len;

	/* Fill up the buffer */
	next_dcb_buf->use_skb = false;
	next_dcb_buf->xdp_ndo = !len;
	next_dcb_buf->len = next_dcb_buf->map_len + pad_len;
	next_dcb_buf->dma_addr = dma_addr;
	next_dcb_buf->n_dbs = 2;
	next_dcb_buf->used = true;
	next_dcb_buf->ptp = false;
	next_dcb_buf->dev = port->dev;

	status[0] = FDMA_DCB_STATUS_SOF |
		    FDMA_DCB_STATUS_BLOCKO(0) |
		    FDMA_DCB_STATUS_BLOCKL(next_dcb_buf->map_len);
	status[1] = FDMA_DCB_STATUS_EOF |
		    FDMA_DCB_STATUS_INTR |
		    FDMA_DCB_STATUS_BLOCKO(0) |
		    FDMA_DCB_STATUS_BLOCKL(pad_len);

	fdma_dcb_advance(tx->fdma);
	tx->last_intr = true;

	__fdma_dcb_add(tx->fdma,
		       next_to_use,
		       0,
		       status,
		       next_dcb_buf->n_dbs,
		       &fdma_nextptr_cb,
		       &lan966x_fdma_xdp_tx_dataptr_cb);

	/* Start the transmission */
	lan966x_fdma_tx_start(tx);

out:
	spin_unlock(&lan966x->tx_lock);

	return ret;
}

int lan966x_fdma_xmit(struct sk_buff *skb, __be32 *ifh, struct net_device *dev,
		      bool more)
{
	struct lan966x_port *port = netdev_priv(dev);
	struct lan966x *lan966x = port->lan966x;
	struct lan966x_tx_dcb_buf *next_dcb_buf;
	struct lan966x_tx *tx = &lan966x->tx;
	u64 status[FDMA_TX_DCB_MAX_DBS];
	dma_addr_t frag_dma_addr = 0;
	int needed_headroom;
	int needed_tailroom;
	dma_addr_t dma_addr;
	u32 frag_len = 0;
	bool head_mapped;
	int next_to_use;
	int n_dbs = 1;
	u32 head_len;
	u32 head_off;
	u64 intr = 0;
	int err;

	/* Get next index */
	next_to_use = lan966x_fdma_get_next_dcb(tx);
	if (next_to_use < 0) {
		netif_stop_queue(dev);
		if (skb_shinfo(skb)->tx_flags & SKBTX_HW_TSTAMP &&
		    LAN966X_SKB_CB(skb)->rew_op == IFH_REW_OP_TWO_STEP_PTP)
			lan966x_ptp_txtstamp_release(port, skb);
		return NETDEV_TX_BUSY;
	}

	if (__skb_put_padto(skb, ETH_ZLEN, false)) {
		dev->stats.tx_dropped++;
		err = NETDEV_TX_OK;
		goto release;
	}

	if ((skb_shinfo(skb)->nr_frags > 1 || skb_has_frag_list(skb)) &&
	    __skb_linearize(skb)) {
		dev->stats.tx_dropped++;
		err = NETDEV_TX_OK;
		goto release;
	}

	/* skb processing */
	needed_headroom = max_t(int, IFH_LEN_BYTES - skb_headroom(skb), 0);
	needed_tailroom = skb_is_nonlinear(skb) ? 0 :
			  max_t(int, ETH_FCS_LEN - skb_tailroom(skb), 0);
	if (needed_headroom || needed_tailroom || skb_header_cloned(skb)) {
		err = pskb_expand_head(skb, needed_headroom, needed_tailroom,
				       GFP_ATOMIC);
		if (unlikely(err)) {
			dev->stats.tx_dropped++;
			err = NETDEV_TX_OK;
			goto release;
		}
	}

	skb_tx_timestamp(skb);
	skb_push(skb, IFH_LEN_BYTES);
	memcpy(skb->data, ifh, IFH_LEN_BYTES);
	if (!skb_is_nonlinear(skb))
		skb_put(skb, ETH_FCS_LEN);

	head_len = skb_headlen(skb);
	head_mapped = head_len > FDMA_TX_HEAD_SZ;
	if (head_mapped) {
		dma_addr = dma_map_single(lan966x->dev,
					  skb->data,
					  head_len,
					  DMA_TO_DEVICE);
		if (dma_mapping_error(lan966x->dev, dma_addr)) {
			dev->stats.tx_dropped++;
			err = NETDEV_TX_OK;
			goto release;
		}
	} else {
		head_off = next_to_use * FDMA_TX_HEAD_SZ;
		memcpy(tx->head + head_off, skb->data, head_len);
		dma_addr = tx->head_dma + head_off;
	}

	if (skb_is_nonlinear(skb)) {
		skb_frag_t *frag = &skb_shinfo(skb)->frags[0];

		frag_len = skb_frag_size(frag);
		frag_dma_addr = skb_frag_dma_map(lan966x->dev,
						 frag,
						 0,
						 frag_len,
						 DMA_TO_DEVICE);
		if (dma_mapping_error(lan966x->dev, frag_dma_addr)) {
			if (head_mapped)
				dma_unmap_single(lan966x->dev,
						 dma_addr,
						 head_len,
						 DMA_TO_DEVICE);
			dev->stats.tx_dropped++;
			err = NETDEV_TX_OK;
			goto release;
		}
	}

	/* Fill up the buffer */
	next_dcb_buf = &tx->dcbs_buf[next_to_use];
	next_dcb_buf->use_skb = true;
	next_dcb_buf->data.skb = skb;
	next_dcb_buf->xdp_ndo = false;
	next_dcb_buf->len = skb->len + (frag_len ? ETH_FCS_LEN : 0);
	next_dcb_buf->dma_addr = dma_addr;
	next_dcb_buf->map_len = head_len;
	next_dcb_buf->head_mapped = head_mapped;
	next_dcb_buf->frag_dma_addr = frag_dma_addr;
	next_dcb_buf->frag_len = frag_len;
	next_dcb_buf->used = true;
	next_dcb_buf->ptp = false;
	next_dcb_buf->dev = dev;

	if (skb_shinfo(skb)->tx_flags & SKBTX_HW_TSTAMP &&
	    LAN966X_SKB_CB(skb)->rew_op == IFH_REW_OP_TWO_STEP_PTP)
		next_dcb_buf->ptp = true;

	fdma_dcb_advance(tx->fdma);
	if (tx->fdma->dcb_index % 2 || !more)
		intr = FDMA_DCB_STATUS_INTR;
	tx->last_intr = !!intr;

	status[0] = FDMA_DCB_STATUS_SOF |
		    FDMA_DCB_STATUS_BLOCKO(0) |
		    FDMA_DCB_STATUS_BLOCKL(head_len);

	if (frag_len) {
		status[1] = FDMA_DCB_STATUS_BLOCKO(0) |
			    FDMA_DCB_STATUS_BLOCKL(frag_len);
		status[2] = FDMA_DCB_STATUS_BLOCKO(0) |
			    FDMA_DCB_STATUS_BLOCKL(ETH_FCS_LEN);
		n_dbs = 3;
	}

	status[n_dbs - 1] |= FDMA_DCB_STATUS_EOF | intr;
	next_dcb_buf->n_dbs = n_dbs;

	__fdma_dcb_add(tx->fdma,
		       next_to_use,
		       0,
		       status,
		       n_dbs,
		       &fdma_nextptr_cb,
		       &lan966x_fdma_tx_dataptr_cb);

	/* Start the transmission */
	lan966x_fdma_tx_start(tx);

	return NETDEV_TX_OK;

release:
	if (skb_shinfo(skb)->tx_flags & SKBTX_HW_TSTAMP &&
	    LAN966X_SKB_CB(skb)->rew_op == IFH_REW_OP_TWO_STEP_PTP)
		lan966x_ptp_txtstamp_release(port, skb);

	dev_kfree_skb_any(skb);

	if (!more && lan966x->fdma_tx_napi)
		lan966x_fdma_tx_kick(lan966x);

	return err;
}

static int lan966x_fdma_get_max_mtu(struct lan966x *lan966x)
{
	int max_mtu = 0;
	int i;

	for (i = 0; i < lan966x->num_phys_ports; ++i) {
		struct lan966x_port *port;
		int mtu;

		port = lan966x->ports[i];
		if (!port)
			continue;

		mtu = lan_rd(lan966x, DEV_MAC_MAXLEN_CFG(port->chip_port));
		if (mtu > max_mtu)
			max_mtu = mtu;
	}

	return max_mtu;
}

int lan966x_qsys_sw_status(struct lan966x *lan966x)
{
	return lan_rd(lan966x, QSYS_SW_STATUS(CPU_PORT));
}

static int lan966x_fdma_reload(struct lan966x *lan966x, int new_mtu)
{
	struct page *(*old_pages)[FDMA_RX_DCB_MAX_DBS];
	struct page_pool *page_pool;
	struct fdma fdma_rx_old;
	int page_order, max_mtu;
	int err, i, j;

	old_pages = kmalloc(sizeof(lan966x->rx.page), GFP_KERNEL);
	if (!old_pages)
		return -ENOMEM;

	napi_synchronize(&lan966x->napi);
	napi_disable(&lan966x->napi);
	if (lan966x->fdma_tx_napi)
		napi_disable(&lan966x->napi_tx);
	lan966x_fdma_stop_netdev(lan966x);
	lan966x_fdma_rx_drop_partial(&lan966x->rx);

	/* Store these for later to free them */
	memcpy(old_pages, lan966x->rx.page, sizeof(lan966x->rx.page));
	fdma_rx_old = *lan966x->rx.fdma;
	page_pool = lan966x->rx.page_pool;
	page_order = lan966x->rx.page_order;
	max_mtu = lan966x->rx.max_mtu;

	lan966x_fdma_rx_disable(&lan966x->rx);
	lan966x_fdma_rx_set_block_layout(&lan966x->rx, new_mtu);
	err = lan966x_fdma_rx_alloc(&lan966x->rx);
	if (err)
		goto restore;
	lan966x_fdma_rx_start(&lan966x->rx);

	for (i = 0; i < fdma_rx_old.n_dcbs; ++i)
		for (j = 0; j < fdma_rx_old.n_dbs; ++j)
			if (old_pages[i][j])
				page_pool_put_full_page(page_pool,
							old_pages[i][j], false);

	fdma_free_coherent(lan966x->dev, &fdma_rx_old);
	page_pool_destroy(page_pool);

	lan966x_fdma_wakeup_netdev(lan966x);
	if (lan966x->fdma_tx_napi)
		napi_enable(&lan966x->napi_tx);
	napi_enable(&lan966x->napi);

	local_bh_disable();
	napi_schedule(&lan966x->napi);
	if (lan966x->fdma_tx_napi)
		napi_schedule(&lan966x->napi_tx);
	local_bh_enable();

	kfree(old_pages);
	return 0;
restore:
	lan966x->rx.page_pool = page_pool;
	lan966x->rx.page_order = page_order;
	lan966x->rx.max_mtu = max_mtu;
	memcpy(lan966x->rx.fdma, &fdma_rx_old, sizeof(struct fdma));
	/*
	 * lan966x_fdma_rx_alloc_page_pool() registered the new pool with
	 * each port's XDP RXQ before the allocation failed. The new pool is
	 * destroyed by lan966x_fdma_rx_alloc(), so restore the old pool's
	 * registration before restarting RX.
	 */
	for (i = 0; i < lan966x->num_phys_ports; i++) {
		if (!lan966x->ports[i])
			continue;

		xdp_rxq_info_unreg_mem_model(&lan966x->ports[i]->xdp_rxq);
		xdp_rxq_info_reg_mem_model(&lan966x->ports[i]->xdp_rxq,
					   MEM_TYPE_PAGE_POOL, page_pool);
	}

	lan966x_fdma_rx_start(&lan966x->rx);

	lan966x_fdma_wakeup_netdev(lan966x);
	if (lan966x->fdma_tx_napi)
		napi_enable(&lan966x->napi_tx);
	napi_enable(&lan966x->napi);

	local_bh_disable();
	napi_schedule(&lan966x->napi);
	if (lan966x->fdma_tx_napi)
		napi_schedule(&lan966x->napi_tx);
	local_bh_enable();

	kfree(old_pages);
	return err;
}

int lan966x_fdma_get_max_frame(struct lan966x *lan966x)
{
	return lan966x_fdma_get_max_mtu(lan966x) +
	       IFH_LEN_BYTES +
	       SKB_DATA_ALIGN(sizeof(struct skb_shared_info)) +
	       VLAN_HLEN * 2 +
	       XDP_PACKET_HEADROOM;
}

static int __lan966x_fdma_reload(struct lan966x *lan966x, int max_mtu)
{
	int err;
	u32 val;

	/* Disable the CPU port */
	lan_rmw(QSYS_SW_PORT_MODE_PORT_ENA_SET(0),
		QSYS_SW_PORT_MODE_PORT_ENA,
		lan966x, QSYS_SW_PORT_MODE(CPU_PORT));

	/* Flush the CPU queues */
	readx_poll_timeout(lan966x_qsys_sw_status, lan966x,
			   val, !(QSYS_SW_STATUS_EQ_AVAIL_GET(val)),
			   READL_SLEEP_US, READL_TIMEOUT_US);

	/* Add a sleep in case there are frames between the queues and the CPU
	 * port
	 */
	usleep_range(1000, 2000);

	err = lan966x_fdma_reload(lan966x, max_mtu);

	/* Enable back the CPU port */
	lan_rmw(QSYS_SW_PORT_MODE_PORT_ENA_SET(1),
		QSYS_SW_PORT_MODE_PORT_ENA,
		lan966x,  QSYS_SW_PORT_MODE(CPU_PORT));

	return err;
}

int lan966x_fdma_change_mtu(struct lan966x *lan966x)
{
	int max_mtu;

	max_mtu = lan966x_fdma_get_max_frame(lan966x);
	if (max_mtu == lan966x->rx.max_mtu)
		return 0;

	return __lan966x_fdma_reload(lan966x, max_mtu);
}

int lan966x_fdma_reload_page_pool(struct lan966x *lan966x)
{
	int max_mtu;

	max_mtu = lan966x_fdma_get_max_frame(lan966x);
	return __lan966x_fdma_reload(lan966x, max_mtu);
}

int lan966x_fdma_set_rx_buf_len(struct lan966x *lan966x, u32 buf_len)
{
	struct lan966x_rx *rx = &lan966x->rx;
	u32 old = rx->buf_len;
	int err;

	if (buf_len == old)
		return 0;

	rx->buf_len = buf_len;

	if (!lan966x_fdma_rx_multi_db(rx, old, rx->max_mtu) &&
	    !lan966x_fdma_rx_multi_db(rx, buf_len, rx->max_mtu))
		return 0;

	err = lan966x_fdma_reload_page_pool(lan966x);
	if (err)
		rx->buf_len = old;

	return err;
}

void lan966x_fdma_netdev_init(struct lan966x *lan966x, struct net_device *dev)
{
	const struct lan966x_ops *ops = &lan966x->data->ops;
	int i;

	if (lan966x->fdma_ndev)
		return;

	lan966x->fdma_ndev = dev;
	netif_napi_add_config(dev, &lan966x->napi, ops->fdma_poll, 0);
	netif_napi_set_irq(&lan966x->napi, lan966x->fdma_irq);
	napi_enable(&lan966x->napi);

	if (!ops->fdma_tx_poll)
		return;

	hrtimer_setup(&lan966x->tx.timer,
		      lan966x_fdma_tx_timer,
		      CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	netif_napi_add_config(dev, &lan966x->napi_tx, ops->fdma_tx_poll, 1);
	netif_napi_set_irq(&lan966x->napi_tx, lan966x->fdma_irq);
	napi_enable(&lan966x->napi_tx);
	lan966x->fdma_tx_napi = true;

	rtnl_lock();
	netif_queue_set_napi(dev, 0, NETDEV_QUEUE_TYPE_RX, &lan966x->napi);
	for (i = 0; i < dev->real_num_tx_queues; i++)
		netif_queue_set_napi(dev, i, NETDEV_QUEUE_TYPE_TX,
				     &lan966x->napi_tx);
	rtnl_unlock();
}

void lan966x_fdma_netdev_deinit(struct lan966x *lan966x, struct net_device *dev)
{
	if (lan966x->fdma_ndev != dev)
		return;

	if (lan966x->fdma_tx_napi) {
		hrtimer_cancel(&lan966x->tx.timer);
		netif_napi_del(&lan966x->napi_tx);
		lan966x->fdma_tx_napi = false;
	}

	netif_napi_del(&lan966x->napi);
	lan966x->fdma_ndev = NULL;
}

static struct fdma lan966x_fdma_tx = {
	.channel_id = FDMA_INJ_CHANNEL,
	.n_dcbs = 512,
	.n_dbs = FDMA_TX_DCB_MAX_DBS,
	.ops = {
		.dataptr_cb = &lan966x_fdma_tx_dataptr_cb,
		.nextptr_cb = &fdma_nextptr_cb,
	},
};

static struct fdma lan966x_fdma_rx = {
	.channel_id = FDMA_XTR_CHANNEL,
	.n_dcbs = 512,
	.n_dbs = 1,
	.ops = {
		.dataptr_cb = &lan966x_fdma_rx_dataptr_cb,
		.nextptr_cb = &fdma_nextptr_cb,
	},
};

int lan966x_fdma_init(struct lan966x *lan966x)
{
	int err;

	if (!lan966x->fdma)
		return 0;

	lan966x->rx.lan966x = lan966x;
	lan966x->rx.fdma = &lan966x_fdma_rx;
	lan966x->rx.fdma->priv = lan966x;
	lan966x->rx.fdma->size = fdma_get_size(lan966x->rx.fdma);
	lan966x_fdma_rx_set_block_layout(&lan966x->rx,
					 lan966x_fdma_get_max_frame(lan966x));

	lan966x->tx.lan966x = lan966x;
	lan966x->tx.fdma = &lan966x_fdma_tx;
	lan966x->tx.fdma->priv = lan966x;
	lan966x->tx.fdma->size = fdma_get_size(lan966x->tx.fdma);
	lan966x->tx.fdma->db_size = PAGE_SIZE << lan966x->rx.page_order;

	err = lan966x_fdma_rx_alloc(&lan966x->rx);
	if (err)
		return err;

	err = lan966x_fdma_tx_alloc(&lan966x->tx);
	if (err) {
		lan966x_fdma_rx_free_pages(&lan966x->rx);
		fdma_free_coherent(lan966x->dev, lan966x->rx.fdma);
		page_pool_destroy(lan966x->rx.page_pool);
		return err;
	}

	lan966x_fdma_rx_start(&lan966x->rx);

	return 0;
}

void lan966x_fdma_deinit(struct lan966x *lan966x)
{
	if (!lan966x->fdma)
		return;

	lan966x_fdma_rx_disable(&lan966x->rx);
	lan966x_fdma_tx_disable(&lan966x->tx);

	napi_synchronize(&lan966x->napi);
	napi_disable(&lan966x->napi);
	if (lan966x->fdma_tx_napi) {
		hrtimer_cancel(&lan966x->tx.timer);
		napi_disable(&lan966x->napi_tx);
	}

	lan966x_fdma_rx_drop_partial(&lan966x->rx);
	lan966x_fdma_rx_free_pages(&lan966x->rx);
	fdma_free_coherent(lan966x->dev, lan966x->rx.fdma);
	page_pool_destroy(lan966x->rx.page_pool);
	lan966x_fdma_tx_free(&lan966x->tx);
}
