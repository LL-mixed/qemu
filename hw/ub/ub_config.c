/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2023-2024. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.

 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.

 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <http://www.gnu.org/licenses/>.
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/arm/virt.h"
#include "hw/qdev-properties.h"
#include "hw/ub/ub.h"
#include "hw/ub/ub_bus.h"
#include "hw/ub/ub_ubc.h"
#include "hw/ub/ub_config.h"
#include "hw/ub/hisi/ub_fm.h"
#include "qemu/log.h"
#include "migration/vmstate.h"
#include "qapi/error.h"

UbCfgAddrMapEntry *g_ub_cfg_addr_map_table = NULL;
uint32_t g_emulated_ub_cfg_size;

static inline uint32_t ub_cfg_emulated_slice_size(int idx)
{
    if (idx >= UB_CFG_GENERAL_SLICES_NUM &&
        idx < UB_CFG_GENERAL_SLICES_NUM + UB_DEV_MAX_NUM_OF_PORT) {
        return UB_PORT_EMULATED_SLICE_SIZE;
    }

    return UB_CFG_SLICE_SIZE;
}

uint64_t ub_cfg_slice_start_offset[UB_CFG_EMULATED_SLICES_NUM] = {
    [CFG0_BASIC]        = 0x0,
    [CAP1_RSV]          = 0x100,
    [CAP2_SHP]          = 0x200,
    [CAP3_ERR_RECORD]   = 0x300,
    [CAP4_ERR_INFO]     = 0x400,
    [CAP5_EMQ]          = 0x500,
    [CFG1_BASIC]        = 0x10000,
    [CAP1_DECODER]      = 0x10100,
    [CAP2_JETTY]        = 0x10200,
    [CAP3_INT_TYPE1]    = 0x10300,
    [CAP4_INT_TYPE2]    = 0x10400,
    [CAP5_RSV]          = 0x10500,
    [CAP6_UB_MEM]       = 0x10600,
    [CFG0_PORT_BASIC]   = 0x20000,
    [CFG0_ROUTE_TABLE]  = 0xF0000000,
};

static void ub_cfg_display_addr_map_table(void)
{
    int i;

    for (i = 0; i < UB_CFG_SLICE_NUMS; i++) {
        qemu_log("map_table[%d]---start_addr: 0x%lx, mapped_offset: 0x%lx\n", i,
                 g_ub_cfg_addr_map_table[i].start_addr, g_ub_cfg_addr_map_table[i].mapped_offset);
    }
}

int ub_cfg_addr_map_table_init(void)
{
    int i, idx;

    /* used in all qemu lifecycle, be freed when qemu exit */
    g_ub_cfg_addr_map_table = malloc(UB_CFG_SLICE_NUMS * sizeof(UbCfgAddrMapEntry));
    if (!g_ub_cfg_addr_map_table) {
        qemu_log("failed to malloc for g_ub_cfg_addr_map_table\n");
        return -1;
    }

    /* fill general slice map table */
    for (i = 0; i < UB_CFG_GENERAL_SLICES_NUM; i++) {
        g_ub_cfg_addr_map_table[i].start_addr = ub_cfg_slice_start_offset[i];
        g_ub_cfg_addr_map_table[i].start_addr *= UB_CFG_START_OFFSET_GRANU;
        g_ub_cfg_addr_map_table[i].mapped_offset = i * UB_CFG_SLICE_SIZE;
    }

    /* fill port info slice map table */
    for (i = 0; i < UB_DEV_MAX_NUM_OF_PORT; i++) {
        idx = UB_CFG_GENERAL_SLICES_NUM + i;
        g_ub_cfg_addr_map_table[idx].start_addr = ub_cfg_slice_start_offset[CFG0_PORT_BASIC];
        g_ub_cfg_addr_map_table[idx].start_addr *= UB_CFG_START_OFFSET_GRANU;
        g_ub_cfg_addr_map_table[idx].start_addr += i * UB_PORT_SZ;
        g_ub_cfg_addr_map_table[idx].mapped_offset =
            UB_CFG_GENERAL_SLICES_NUM * UB_CFG_SLICE_SIZE +
            i * UB_PORT_EMULATED_SLICE_SIZE;
    }

    /* fill route table slice map table */
    idx = UB_CFG_GENERAL_SLICES_NUM + UB_DEV_MAX_NUM_OF_PORT;
    g_ub_cfg_addr_map_table[idx].start_addr = ub_cfg_slice_start_offset[CFG0_ROUTE_TABLE];
    g_ub_cfg_addr_map_table[idx].start_addr *= UB_CFG_START_OFFSET_GRANU;
    g_ub_cfg_addr_map_table[idx].mapped_offset =
        UB_CFG_GENERAL_SLICES_NUM * UB_CFG_SLICE_SIZE +
        UB_DEV_MAX_NUM_OF_PORT * UB_PORT_EMULATED_SLICE_SIZE;

    g_emulated_ub_cfg_size = UB_CFG_GENERAL_SLICES_NUM * UB_CFG_SLICE_SIZE +
        UB_DEV_MAX_NUM_OF_PORT * UB_PORT_EMULATED_SLICE_SIZE +
        UB_CFG_SLICE_SIZE;
    qemu_log("each ub-dev emulated ub cfg size is 0x%x bytes\n", g_emulated_ub_cfg_size);

    return 0;
}

uint32_t ub_emulated_config_size(void)
{
    return g_emulated_ub_cfg_size;
}

uint64_t ub_cfg_offset_to_emulated_offset(uint64_t offset, bool check_success)
{
    uint64_t emulate_offset = UINT64_MAX;
    int i;
    uint64_t diff;

    for (i = 0; i < UB_CFG_SLICE_NUMS; i++) {
        if (offset < g_ub_cfg_addr_map_table[i].start_addr) {
            break;
        }

        diff = offset - g_ub_cfg_addr_map_table[i].start_addr;
        if (diff >= ub_cfg_emulated_slice_size(i)) {
            continue;
        }

        emulate_offset = g_ub_cfg_addr_map_table[i].mapped_offset + diff;
        break;
    }

    if (check_success) {
        if (emulate_offset == UINT64_MAX) {
            ub_cfg_display_addr_map_table();
            qemu_log("failed to convert offset 0x%lx to emulated offset\n", offset);
            assert(emulate_offset != UINT64_MAX);
        }
    }

    return emulate_offset;
}

static uint32_t ub_dev_get_cna(UBDevice *dev)
{
    uint64_t emulated_offset = ub_cfg_offset_to_emulated_offset(UB_CFG0_BASIC_NA_INFO_START, true);
    ConfigNetAddrInfo *net_addr_info = (ConfigNetAddrInfo *)(dev->config + emulated_offset);
    uint32_t dev_cna = net_addr_info->primary_cna;
    return dev_cna;
}

UBDevice *ub_find_device_by_cna(UBBus *bus, uint32_t dcna)
{
    UBDevice *dev;

    QLIST_FOREACH(dev, &bus->devices, node) {
        if (ub_dev_get_cna(dev) == dcna) {
            return dev;
        }
        if (dev->independent_port_cna && dcna) {
            for (uint32_t port = 0; port < dev->port.port_num; port++) {
                if (ub_get_port_cna(dev, port) == dcna) {
                    return dev;
                }
            }
        }
    }

    return NULL;
}

static void ub_cfg_msg_fill_cq_rq(BusControllerState *s, HiMsgSqe *sqe, MsgPktHeader *header,
                                  CfgMsgPkt *rsp_pkt)
{
    HiMsgCqe cqe;
    uint32_t pi;

    memset(&cqe, 0, sizeof(cqe));
    cqe.type = MSG_RSP;
    cqe.msg_code = UB_MSG_CODE_CFG;
    cqe.sub_msg_code = header->msgetah.sub_msg_code;
    rsp_pkt->header.msgetah.type = MSG_RSP;
    rsp_pkt->header.msgetah.sub_msg_code = header->msgetah.sub_msg_code;

    rsp_pkt->header.nth.scna = header->nth.dcna;
    rsp_pkt->header.nth.dcna = header->nth.scna;
    rsp_pkt->header.deid = EID_GEN(header->seid_h, header->seid_l);
    rsp_pkt->header.seid_h = EID_HIGH(header->deid);
    rsp_pkt->header.seid_l = EID_LOW(header->deid);
    cqe.msn = sqe->msn;
    cqe.p_len = MSG_CFG_PKT_SIZE;
    pi = fill_rq(s, rsp_pkt, sizeof(CfgMsgPkt));
    if (pi == UINT32_MAX) {
        qemu_log("fill rq failed!\n");
        return;
    }
    cqe.status = CQE_SUCCESS;
    cqe.rq_pi = pi;
    (void)fill_cq(s, &cqe);
}

static uint32_t get_dw_mask(uint8_t byte_enable)
{
    uint32_t dw_mask = 0;
    uint32_t bt_mask = 0xff;

    byte_enable &= 0x0f; // for dword, only lower four bits are valid
    while (byte_enable) {
        if (byte_enable & 0x1) {
            dw_mask |= bt_mask;
        }
        bt_mask <<= BITS_PER_BYTE;
        byte_enable >>= 1;
    }
    return dw_mask;
}

static void ub_cfg_rw(BusControllerState *s, HiMsgSqe *sqe,
                      MsgPktHeader *header)
{
    CfgMsgPldReq *payload = NULL;
    CfgMsgPkt rsp_pkt;
    uint32_t local = sqe->local;
    uint64_t cfg_offset = 0;
    uint32_t entity = 0;
    uint32_t dcna = header->nth.dcna;
    UBDevice *ub_dev = NULL;
    UBRemoteDeviceSnapshot remote_snapshot = { 0 };
    bool use_remote_snapshot = false;
    uint32_t dw_mask;
    uint64_t emulated_offset;

    if (header->msgetah.plen != CFG_MSG_PLD_SIZE) {
        qemu_log("invalid len %u, please check driver inside guestos\n",
                 header->msgetah.plen);
        return;
    }
    payload = (CfgMsgPldReq *)header->payload;
    cfg_offset = (uint64_t)payload->req_addr * DWORD_SIZE;
    entity = payload->entity_idx;
    if (cfg_offset == UB_CFG0_EID_0_OFFSET ||
        cfg_offset == UB_CFG0_UPI_OFFSET ||
        cfg_offset == UB_CFG0_FM_CNA_OFFSET ||
        cfg_offset == UB_CFG0_BASIC_NA_INFO_START) {
        qemu_log("ub_cfg_rw enter local=%u dcna=%#x offset=%#" PRIx64
                 " sub=%u entity=%u be=%#x write=%#x\n",
                 local, dcna, cfg_offset, header->msgetah.sub_msg_code,
                 entity, payload->byte_enable, payload->write_data);
    }
    memset(&rsp_pkt, 0, sizeof(CfgMsgPkt));
    memcpy(&rsp_pkt.header, header, sizeof(MsgPktHeader));

    /* Support multiple entities: select per-entity cfg view */
    UBEntityCfgSpace *entity_cfg = NULL;
    BusControllerDev *ubc_dev = s->ubc_dev;

    if (entity > 0) {
        if (!ubc_dev || entity >= ubc_dev->entity_count || entity >= UB_MAX_ENTITIES) {
            qemu_log("ub_cfg_rw: invalid entity_idx=%u (entity_count=%u)\n",
                     entity, ubc_dev ? ubc_dev->entity_count : 0);
            rsp_pkt.header.msgetah.rsp_status = UB_MSG_RSP_REG_ATTR_MISMATCH;
            goto fill_rq_cq;
        }

        entity_cfg = &ubc_dev->entity_cfg_spaces[entity];
        if (!entity_cfg->initialized) {
            qemu_log("ub_cfg_rw: entity_idx=%u cfg space not initialized\n", entity);
            rsp_pkt.header.msgetah.rsp_status = UB_MSG_RSP_REG_ATTR_MISMATCH;
            goto fill_rq_cq;
        }

        qemu_log("ub_cfg_rw: using per-entity cfg space for entity_idx=%u\n", entity);
    }

    /*
     * TODO: Check whether dcna is the unique identifier of the device when the configuration space is read or written.
     * local = 1: ubc or idev, dcna = 0: default to ubc
     * local = 0: ub devices
     */
    if (local && !dcna) {
        ub_dev = UB_DEVICE(s->ubc_dev);
        if (!ub_dev) {
            qemu_log("ubc not config?\n");
            return;
        }
    } else {
        ub_dev = ub_find_device_by_cna(s->bus, dcna);
        if (!ub_dev &&
            ub_load_remote_device_snapshot_by_cna(dcna, &remote_snapshot, NULL)) {
            use_remote_snapshot = true;
        }
        if (!ub_dev && !use_remote_snapshot) {
            qemu_log("device not found. dcna %u\n", dcna);
            return;
        }
    }

    rsp_pkt.header.msgetah.rsp_status = UB_MSG_RSP_SUCCESS;
    /*
     * Do NOT check cfg_offset against ub_emulated_config_size() here.
     * The actual offset → emulated_offset mapping is done per-slice by
     * ub_cfg_offset_to_emulated_offset(), which correctly validates the
     * offset range.  The emulated config size is the contiguous backing
     * store size, which is much smaller than the sparse guest-side address
     * space — so a cfg_offset can be larger than the emulated size while
     * still mapping to a valid emulated_offset.
     */
    dw_mask = get_dw_mask(payload->byte_enable);
    switch (header->msgetah.sub_msg_code) {
    case UB_CFG0_READ:
    case UB_CFG1_READ:
        if (use_remote_snapshot) {
            switch (cfg_offset) {
            case UB_CFG0_BASIC_NA_INFO_START:
                rsp_pkt.pld.rsp.read_data = remote_snapshot.primary_cna;
                qemu_log("ub_cfg_rw snapshot read dev=%s dcna=%#x offset=%#" PRIx64
                         " primary_cna=%#x\n",
                         remote_snapshot.device_id, dcna, cfg_offset,
                         remote_snapshot.primary_cna);
                break;
            case UB_CFG0_EID_0_OFFSET:
                rsp_pkt.pld.rsp.read_data = remote_snapshot.eid;
                qemu_log("ub_cfg_rw snapshot read dev=%s dcna=%#x offset=%#" PRIx64
                         " eid=%#x\n",
                         remote_snapshot.device_id, dcna, cfg_offset,
                         remote_snapshot.eid);
                break;
            case UB_CFG0_UPI_OFFSET:
                rsp_pkt.pld.rsp.read_data = remote_snapshot.upi;
                qemu_log("ub_cfg_rw snapshot read dev=%s dcna=%#x offset=%#" PRIx64
                         " upi=%#x\n",
                         remote_snapshot.device_id, dcna, cfg_offset,
                         remote_snapshot.upi);
                break;
            case UB_CFG0_FM_CNA_OFFSET:
                rsp_pkt.pld.rsp.read_data = remote_snapshot.fm_cna;
                qemu_log("ub_cfg_rw snapshot read dev=%s dcna=%#x offset=%#" PRIx64
                         " fm_cna=%#x\n",
                         remote_snapshot.device_id, dcna, cfg_offset,
                         remote_snapshot.fm_cna);
                break;
            default:
                rsp_pkt.header.msgetah.rsp_status = UB_MSG_RSP_INVALID_ADDR;
                break;
            }
        } else if (ub_dev->config_read) {
            /* 选择配置空间 */
            uint8_t *cfg_base = entity_cfg ? entity_cfg->cfg_base : ub_dev->config;
            uint64_t emulated_offset = ub_cfg_offset_to_emulated_offset(cfg_offset, false);

            if (emulated_offset != UINT64_MAX) {
                rsp_pkt.pld.rsp.read_data = *(uint32_t *)(cfg_base + emulated_offset) & dw_mask;
            } else {
                rsp_pkt.header.msgetah.rsp_status = UB_MSG_RSP_INVALID_ADDR;
            }

            if (cfg_offset == UB_CFG0_EID_0_OFFSET ||
                cfg_offset == UB_CFG0_UPI_OFFSET ||
                cfg_offset == UB_CFG0_FM_CNA_OFFSET ||
                cfg_offset == UB_CFG0_BASIC_NA_INFO_START) {
                qemu_log("ub_cfg_rw local read dev=%s local=%u dcna=%#x offset=%#" PRIx64
                         " entity=%u data=%#x\n",
                         ub_dev->qdev.id ? ub_dev->qdev.id : "<unknown>",
                         local, dcna, cfg_offset, entity, rsp_pkt.pld.rsp.read_data);
            }
        } else {
            qemu_log("dev: %s read config func NULL\n", ub_dev->qdev.id);
        }
        break;
    case UB_CFG0_WRITE:
    case UB_CFG1_WRITE:
        if (use_remote_snapshot && !ub_dev) {
            Error *local_err = NULL;

            if (!ub_update_remote_device_snapshot_cfg_by_cna(dcna, cfg_offset,
                                                             payload->write_data,
                                                             dw_mask, &local_err)) {
                if (local_err) {
                    qemu_log("ub_cfg_rw remote write snapshot update failed: %s\n",
                             error_get_pretty(local_err));
                    error_free(local_err);
                }
                rsp_pkt.header.msgetah.rsp_status = UB_MSG_RSP_INVALID_ADDR;
                goto fill_rq_cq;
            }
            qemu_log("ub_cfg_rw remote write snapshot updated dev=%s dcna=%#x offset=%#" PRIx64
                     " data=%#x\n",
                     remote_snapshot.device_id, dcna, cfg_offset, payload->write_data);
            if (ub_fm_kick_by_cna(dcna, &local_err) < 0) {
                qemu_log("ub_fm_kick_by_cna failed: %s\n", error_get_pretty(local_err));
                error_free(local_err);
            }
            goto fill_rq_cq;
        }

        if (!ub_dev) {
            rsp_pkt.header.msgetah.rsp_status = UB_MSG_RSP_INVALID_ADDR;
            goto fill_rq_cq;
        }

        /* 选择配置空间 */
        uint8_t *cfg_base = entity_cfg ? entity_cfg->cfg_base : ub_dev->config;
        emulated_offset = ub_cfg_offset_to_emulated_offset(cfg_offset, false);

        if (emulated_offset != UINT64_MAX) {
            uint32_t *cfg_ptr = (uint32_t *)(cfg_base + emulated_offset);
            uint32_t wmask = entity_cfg ? dw_mask : *((uint32_t *)(&ub_dev->wmask[emulated_offset]));

            if (!wmask) {
                rsp_pkt.header.msgetah.rsp_status = UB_MSG_RSP_REG_ATTR_MISMATCH;
                qemu_log_mask(LOG_GUEST_ERROR,
                              "register cannot be written: dev=%s eid=0x%x dev_type=%u guid_type=%u cfg_offset=0x%" PRIx64 " emu=0x%" PRIx64 " entity=%u\n",
                              ub_dev->qdev.id ? ub_dev->qdev.id : "(null)", ub_dev->eid, ub_dev->dev_type,
                              ub_dev->guid.type, cfg_offset, emulated_offset, entity);
                goto fill_rq_cq;
            }

            *cfg_ptr = (*cfg_ptr & ~wmask) | (payload->write_data & wmask);

            if (cfg_offset == UB_CFG0_EID_0_OFFSET ||
                cfg_offset == UB_CFG0_UPI_OFFSET ||
                cfg_offset == UB_CFG0_FM_CNA_OFFSET ||
                cfg_offset == UB_CFG0_BASIC_NA_INFO_START) {
                qemu_log("ub_cfg_rw local write dev=%s local=%u dcna=%#x offset=%#" PRIx64
                         " entity=%u data=%#x\n",
                         ub_dev->qdev.id ? ub_dev->qdev.id : "<unknown>",
                         local, dcna, cfg_offset, entity, payload->write_data);
            }
        }
        break;
    default:
        break;
    }
fill_rq_cq:
    ub_cfg_msg_fill_cq_rq(s, sqe, header, &rsp_pkt);
}

void handle_msg_cfg(void *opaque, HiMsgSqe *sqe, void *payload)
{
    BusControllerState *s = opaque;
    MsgPktHeader *header = (MsgPktHeader *)payload;
    MsgExtendedHeader *msgetah = &header->msgetah;

    if (msgetah->msg_code != UB_MSG_CODE_CFG ||
        msgetah->sub_msg_code >= UB_CFG_MAX_SUB_MSG_CODE) {
        qemu_log("invalid msg code %u or sub msg code %u, "
                 "please check the driver inside guestos\n",
                 msgetah->msg_code, msgetah->sub_msg_code);
        return;
    }

    qemu_log("handle_msg_cfg local=%u msn=%u sub=%u code=%u\n",
             sqe->local, sqe->msn, msgetah->sub_msg_code, msgetah->code);

    ub_cfg_rw(s, sqe, header);
}
