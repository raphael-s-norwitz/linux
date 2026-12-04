/*
 * Copyright (c) 2018, Mellanox Technologies inc.  All rights reserved.
 *
 * This software is available to you under a choice of one of two
 * licenses.  You may choose to be licensed under the terms of the GNU
 * General Public License (GPL) Version 2, available from the file
 * COPYING in the main directory of this source tree, or the
 * OpenIB.org BSD license below:
 *
 *     Redistribution and use in source and binary forms, with or
 *     without modification, are permitted provided that the following
 *     conditions are met:
 *
 *      - Redistributions of source code must retain the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer.
 *
 *      - Redistributions in binary form must reproduce the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer in the documentation and/or other materials
 *        provided with the distribution.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#ifndef MLX5_USER_IOCTL_CMDS_H
#define MLX5_USER_IOCTL_CMDS_H

#include <linux/types.h>
#include <rdma/ib_user_ioctl_cmds.h>

enum mlx5_ib_create_flow_action_attrs {
	/* This attribute belong to the driver namespace */
	MLX5_IB_ATTR_CREATE_FLOW_ACTION_FLAGS = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_dm_methods {
	MLX5_IB_METHOD_DM_MAP_OP_ADDR  = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_DM_QUERY,
};

enum mlx5_ib_dm_map_op_addr_attrs {
	MLX5_IB_ATTR_DM_MAP_OP_ADDR_REQ_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DM_MAP_OP_ADDR_REQ_OP,
	MLX5_IB_ATTR_DM_MAP_OP_ADDR_RESP_START_OFFSET,
	MLX5_IB_ATTR_DM_MAP_OP_ADDR_RESP_PAGE_INDEX,
};

enum mlx5_ib_query_dm_attrs {
	MLX5_IB_ATTR_QUERY_DM_REQ_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_QUERY_DM_RESP_START_OFFSET,
	MLX5_IB_ATTR_QUERY_DM_RESP_PAGE_INDEX,
	MLX5_IB_ATTR_QUERY_DM_RESP_LENGTH,
};

enum mlx5_ib_alloc_dm_attrs {
	MLX5_IB_ATTR_ALLOC_DM_RESP_START_OFFSET = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_ALLOC_DM_RESP_PAGE_INDEX,
	MLX5_IB_ATTR_ALLOC_DM_REQ_TYPE,
};

enum mlx5_ib_devx_methods {
	MLX5_IB_METHOD_DEVX_OTHER  = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_DEVX_QUERY_UAR,
	MLX5_IB_METHOD_DEVX_QUERY_EQN,
	MLX5_IB_METHOD_DEVX_SUBSCRIBE_EVENT,
};

enum  mlx5_ib_devx_other_attrs {
	MLX5_IB_ATTR_DEVX_OTHER_CMD_IN = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_OTHER_CMD_OUT,
};

enum mlx5_ib_devx_obj_create_attrs {
	MLX5_IB_ATTR_DEVX_OBJ_CREATE_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_OBJ_CREATE_CMD_IN,
	MLX5_IB_ATTR_DEVX_OBJ_CREATE_CMD_OUT,
};

enum  mlx5_ib_devx_query_uar_attrs {
	MLX5_IB_ATTR_DEVX_QUERY_UAR_USER_IDX = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_QUERY_UAR_DEV_IDX,
};

enum mlx5_ib_devx_obj_destroy_attrs {
	MLX5_IB_ATTR_DEVX_OBJ_DESTROY_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_devx_obj_modify_attrs {
	MLX5_IB_ATTR_DEVX_OBJ_MODIFY_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_OBJ_MODIFY_CMD_IN,
	MLX5_IB_ATTR_DEVX_OBJ_MODIFY_CMD_OUT,
};

enum mlx5_ib_devx_obj_query_attrs {
	MLX5_IB_ATTR_DEVX_OBJ_QUERY_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_OBJ_QUERY_CMD_IN,
	MLX5_IB_ATTR_DEVX_OBJ_QUERY_CMD_OUT,
};

enum mlx5_ib_devx_obj_query_async_attrs {
	MLX5_IB_ATTR_DEVX_OBJ_QUERY_ASYNC_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_OBJ_QUERY_ASYNC_CMD_IN,
	MLX5_IB_ATTR_DEVX_OBJ_QUERY_ASYNC_FD,
	MLX5_IB_ATTR_DEVX_OBJ_QUERY_ASYNC_WR_ID,
	MLX5_IB_ATTR_DEVX_OBJ_QUERY_ASYNC_OUT_LEN,
};

enum mlx5_ib_devx_subscribe_event_attrs {
	MLX5_IB_ATTR_DEVX_SUBSCRIBE_EVENT_FD_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_SUBSCRIBE_EVENT_OBJ_HANDLE,
	MLX5_IB_ATTR_DEVX_SUBSCRIBE_EVENT_TYPE_NUM_LIST,
	MLX5_IB_ATTR_DEVX_SUBSCRIBE_EVENT_FD_NUM,
	MLX5_IB_ATTR_DEVX_SUBSCRIBE_EVENT_COOKIE,
};

enum  mlx5_ib_devx_query_eqn_attrs {
	MLX5_IB_ATTR_DEVX_QUERY_EQN_USER_VEC = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_QUERY_EQN_DEV_EQN,
};

enum mlx5_ib_devx_obj_methods {
	MLX5_IB_METHOD_DEVX_OBJ_CREATE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_DEVX_OBJ_DESTROY,
	MLX5_IB_METHOD_DEVX_OBJ_MODIFY,
	MLX5_IB_METHOD_DEVX_OBJ_QUERY,
	MLX5_IB_METHOD_DEVX_OBJ_ASYNC_QUERY,
};

enum mlx5_ib_var_alloc_attrs {
	MLX5_IB_ATTR_VAR_OBJ_ALLOC_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_VAR_OBJ_ALLOC_MMAP_OFFSET,
	MLX5_IB_ATTR_VAR_OBJ_ALLOC_MMAP_LENGTH,
	MLX5_IB_ATTR_VAR_OBJ_ALLOC_PAGE_ID,
	MLX5_IB_ATTR_VAR_OBJ_ALLOC_FLAGS,
};

enum mlx5_ib_var_obj_destroy_attrs {
	MLX5_IB_ATTR_VAR_OBJ_DESTROY_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_var_obj_methods {
	MLX5_IB_METHOD_VAR_OBJ_ALLOC = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_VAR_OBJ_DESTROY,
};

enum mlx5_ib_uar_alloc_attrs {
	MLX5_IB_ATTR_UAR_OBJ_ALLOC_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_UAR_OBJ_ALLOC_TYPE,
	MLX5_IB_ATTR_UAR_OBJ_ALLOC_MMAP_OFFSET,
	MLX5_IB_ATTR_UAR_OBJ_ALLOC_MMAP_LENGTH,
	MLX5_IB_ATTR_UAR_OBJ_ALLOC_PAGE_ID,
};

enum mlx5_ib_uar_obj_destroy_attrs {
	MLX5_IB_ATTR_UAR_OBJ_DESTROY_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_uar_obj_methods {
	MLX5_IB_METHOD_UAR_OBJ_ALLOC = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_UAR_OBJ_DESTROY,
};

enum mlx5_ib_devx_umem_reg_attrs {
	MLX5_IB_ATTR_DEVX_UMEM_REG_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_UMEM_REG_ADDR,
	MLX5_IB_ATTR_DEVX_UMEM_REG_LEN,
	MLX5_IB_ATTR_DEVX_UMEM_REG_ACCESS,
	MLX5_IB_ATTR_DEVX_UMEM_REG_OUT_ID,
	MLX5_IB_ATTR_DEVX_UMEM_REG_PGSZ_BITMAP,
	MLX5_IB_ATTR_DEVX_UMEM_REG_DMABUF_FD,
};

enum mlx5_ib_devx_umem_dereg_attrs {
	MLX5_IB_ATTR_DEVX_UMEM_DEREG_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_pp_obj_methods {
	MLX5_IB_METHOD_PP_OBJ_ALLOC = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_PP_OBJ_DESTROY,
};

enum mlx5_ib_pp_alloc_attrs {
	MLX5_IB_ATTR_PP_OBJ_ALLOC_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_PP_OBJ_ALLOC_CTX,
	MLX5_IB_ATTR_PP_OBJ_ALLOC_FLAGS,
	MLX5_IB_ATTR_PP_OBJ_ALLOC_INDEX,
};

enum mlx5_ib_pp_obj_destroy_attrs {
	MLX5_IB_ATTR_PP_OBJ_DESTROY_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_devx_umem_methods {
	MLX5_IB_METHOD_DEVX_UMEM_REG = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_DEVX_UMEM_DEREG,
};

enum mlx5_ib_devx_async_cmd_fd_alloc_attrs {
	MLX5_IB_ATTR_DEVX_ASYNC_CMD_FD_ALLOC_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_devx_async_event_fd_alloc_attrs {
	MLX5_IB_ATTR_DEVX_ASYNC_EVENT_FD_ALLOC_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_DEVX_ASYNC_EVENT_FD_ALLOC_FLAGS,
};

enum mlx5_ib_devx_async_cmd_fd_methods {
	MLX5_IB_METHOD_DEVX_ASYNC_CMD_FD_ALLOC = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_devx_async_event_fd_methods {
	MLX5_IB_METHOD_DEVX_ASYNC_EVENT_FD_ALLOC = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_objects {
	MLX5_IB_OBJECT_DEVX = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_OBJECT_DEVX_OBJ,
	MLX5_IB_OBJECT_DEVX_UMEM,
	MLX5_IB_OBJECT_FLOW_MATCHER,
	MLX5_IB_OBJECT_DEVX_ASYNC_CMD_FD,
	MLX5_IB_OBJECT_DEVX_ASYNC_EVENT_FD,
	MLX5_IB_OBJECT_VAR,
	MLX5_IB_OBJECT_PP,
	MLX5_IB_OBJECT_UAR,
	MLX5_IB_OBJECT_STEERING_ANCHOR,
	/*
	 * Verb-only namespace (no per-instance state, no IDR) for the
	 * VFMIG (CRIU SR-IOV migration) per-ucontext save/restore verbs.
	 */
	MLX5_IB_OBJECT_VFMIG,
};

enum mlx5_ib_flow_matcher_create_attrs {
	MLX5_IB_ATTR_FLOW_MATCHER_CREATE_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_FLOW_MATCHER_MATCH_MASK,
	MLX5_IB_ATTR_FLOW_MATCHER_FLOW_TYPE,
	MLX5_IB_ATTR_FLOW_MATCHER_MATCH_CRITERIA,
	MLX5_IB_ATTR_FLOW_MATCHER_FLOW_FLAGS,
	MLX5_IB_ATTR_FLOW_MATCHER_FT_TYPE,
	MLX5_IB_ATTR_FLOW_MATCHER_IB_PORT,
};

enum mlx5_ib_flow_matcher_destroy_attrs {
	MLX5_IB_ATTR_FLOW_MATCHER_DESTROY_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_flow_matcher_methods {
	MLX5_IB_METHOD_FLOW_MATCHER_CREATE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_FLOW_MATCHER_DESTROY,
};

enum mlx5_ib_flow_steering_anchor_create_attrs {
	MLX5_IB_ATTR_STEERING_ANCHOR_CREATE_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_STEERING_ANCHOR_FT_TYPE,
	MLX5_IB_ATTR_STEERING_ANCHOR_PRIORITY,
	MLX5_IB_ATTR_STEERING_ANCHOR_FT_ID,
};

enum mlx5_ib_flow_steering_anchor_destroy_attrs {
	MLX5_IB_ATTR_STEERING_ANCHOR_DESTROY_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_steering_anchor_methods {
	MLX5_IB_METHOD_STEERING_ANCHOR_CREATE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_STEERING_ANCHOR_DESTROY,
};

enum mlx5_ib_device_query_context_attrs {
	MLX5_IB_ATTR_QUERY_CONTEXT_RESP_UCTX = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_create_cq_attrs {
	MLX5_IB_ATTR_CREATE_CQ_UAR_INDEX = UVERBS_ID_DRIVER_NS_WITH_UHW,
	MLX5_IB_ATTR_CREATE_CQ_DBR_BUF_UMEM,
};

enum mlx5_ib_create_qp_attrs {
	MLX5_IB_ATTR_CREATE_QP_DBR_BUF_UMEM = UVERBS_ID_DRIVER_NS_WITH_UHW,
};

enum mlx5_ib_create_srq_attrs {
	MLX5_IB_ATTR_CREATE_SRQ_DBR_BUF_UMEM = UVERBS_ID_DRIVER_NS_WITH_UHW,
};

enum mlx5_ib_reg_dmabuf_mr_attrs {
	MLX5_IB_ATTR_REG_DMABUF_MR_ACCESS_FLAGS = (1U << UVERBS_ID_NS_SHIFT),
};

#define MLX5_IB_DW_MATCH_PARAM 0xA0

struct mlx5_ib_match_params {
	__u32	match_params[MLX5_IB_DW_MATCH_PARAM];
};

enum mlx5_ib_flow_type {
	MLX5_IB_FLOW_TYPE_NORMAL,
	MLX5_IB_FLOW_TYPE_SNIFFER,
	MLX5_IB_FLOW_TYPE_ALL_DEFAULT,
	MLX5_IB_FLOW_TYPE_MC_DEFAULT,
};

enum mlx5_ib_create_flow_flags {
	MLX5_IB_ATTR_CREATE_FLOW_FLAGS_DEFAULT_MISS = 1 << 0,
	MLX5_IB_ATTR_CREATE_FLOW_FLAGS_DROP = 1 << 1,
};

enum mlx5_ib_create_flow_attrs {
	MLX5_IB_ATTR_CREATE_FLOW_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_CREATE_FLOW_MATCH_VALUE,
	MLX5_IB_ATTR_CREATE_FLOW_DEST_QP,
	MLX5_IB_ATTR_CREATE_FLOW_DEST_DEVX,
	MLX5_IB_ATTR_CREATE_FLOW_MATCHER,
	MLX5_IB_ATTR_CREATE_FLOW_ARR_FLOW_ACTIONS,
	MLX5_IB_ATTR_CREATE_FLOW_TAG,
	MLX5_IB_ATTR_CREATE_FLOW_ARR_COUNTERS_DEVX,
	MLX5_IB_ATTR_CREATE_FLOW_ARR_COUNTERS_DEVX_OFFSET,
	MLX5_IB_ATTR_CREATE_FLOW_FLAGS,
};

enum mlx5_ib_destroy_flow_attrs {
	MLX5_IB_ATTR_DESTROY_FLOW_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum mlx5_ib_flow_methods {
	MLX5_IB_METHOD_CREATE_FLOW = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_DESTROY_FLOW,
};

enum mlx5_ib_flow_action_methods {
	MLX5_IB_METHOD_FLOW_ACTION_CREATE_MODIFY_HEADER = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_FLOW_ACTION_CREATE_PACKET_REFORMAT,
};

enum mlx5_ib_create_flow_action_create_modify_header_attrs {
	MLX5_IB_ATTR_CREATE_MODIFY_HEADER_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_CREATE_MODIFY_HEADER_ACTIONS_PRM,
	MLX5_IB_ATTR_CREATE_MODIFY_HEADER_FT_TYPE,
};

enum mlx5_ib_create_flow_action_create_packet_reformat_attrs {
	MLX5_IB_ATTR_CREATE_PACKET_REFORMAT_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_CREATE_PACKET_REFORMAT_TYPE,
	MLX5_IB_ATTR_CREATE_PACKET_REFORMAT_FT_TYPE,
	MLX5_IB_ATTR_CREATE_PACKET_REFORMAT_DATA_BUF,
};

enum mlx5_ib_query_pd_attrs {
	MLX5_IB_ATTR_QUERY_PD_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_QUERY_PD_RESP_PDN,
};

enum mlx5_ib_pd_methods {
	MLX5_IB_METHOD_PD_QUERY = (1U << UVERBS_ID_NS_SHIFT),

};

enum mlx5_ib_device_methods {
	MLX5_IB_METHOD_QUERY_PORT = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_GET_DATA_DIRECT_SYSFS_PATH,
};

enum mlx5_ib_query_port_attrs {
	MLX5_IB_ATTR_QUERY_PORT_PORT_NUM = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_QUERY_PORT,
};

enum mlx5_ib_get_data_direct_sysfs_path_attrs {
	MLX5_IB_ATTR_GET_DATA_DIRECT_SYSFS_PATH = (1U << UVERBS_ID_NS_SHIFT),
};

/*
 * VFMIG ucontext vendor verbs. Methods on the verb-only object
 * MLX5_IB_OBJECT_VFMIG; the calling fd's ucontext is implicit (resolved
 * via ib_uverbs_get_ucontext()).
 *
 * Wire-protocol contract: identifiers in UAR_TABLE / BFREG_COUNT are
 * opaque FW UAR ids and per-bfreg-slot counts respectively, as returned
 * by mlx5 firmware. They are valid only against a destination VHCA whose
 * state was imported by SAVE_VHCA_STATE / LOAD_VHCA_STATE from the
 * source VHCA they were captured on.
 */
enum mlx5_ib_vfmig_methods {
	MLX5_IB_METHOD_VFMIG_QUERY_UCONTEXT = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_METHOD_VFMIG_RESTORE_UCONTEXT,
	/*
	 * Dynamic-UAR (lib_uar_dyn=true / MLX5_LIB_CAP_DYN_UAR) save/restore.
	 * libmlx5 in this mode does not use bfregi->sys_pages[]; UARs are
	 * MLX5_IB_OBJECT_UAR uobjects allocated lazily via UAR_OBJ_ALLOC.
	 * QUERY_DYN_UARS snapshots every outstanding such uobject; a later
	 * RESTORE_DYN_UARS replays them at the same handles/offsets.
	 */
	MLX5_IB_METHOD_VFMIG_QUERY_DYN_UARS,
	MLX5_IB_METHOD_VFMIG_RESTORE_DYN_UARS,
	/*
	 * QUERY_PD: dump-side counterpart to UVERBS_METHOD_RESTORE_PD.
	 * Emit, for the PD resolved through UVERBS_OBJECT_PD on the calling
	 * fd's ufile, the bytes a CRIU plugin needs to drive RESTORE_PD on
	 * the destination side. CRIU learns the source's FW pdn on the
	 * uverbs fd it already holds, under the per-ucontext "if you can see
	 * the ucontext, you can read its metadata" boundary -- no
	 * CAP_NET_ADMIN / cross-netns NLDEV dependency.
	 */
	MLX5_IB_METHOD_VFMIG_QUERY_PD,
	/*
	 * QUERY_CQ: dump-side counterpart to UVERBS_METHOD_RESTORE_CQ.
	 * Emit, for the user CQ resolved through UVERBS_OBJECT_CQ on the
	 * calling fd's ufile, the bytes a CRIU plugin needs to drive
	 * RESTORE_CQ on the destination: a struct mlx5_ib_restore_cq_req
	 * RESP_BLOB (byte-equal to the restore UHW) plus the cqe /
	 * comp_vector / create_flags the restore verb takes as core
	 * attrs. The kernel knows every field trivially; libmlx5 cannot
	 * derive the source CQE-ring / doorbell VAs in CRIU's address
	 * space, which is why the kernel emits them here. Kernel-mode CQs
	 * (no source userspace VAs) reject with -ENXIO.
	 */
	MLX5_IB_METHOD_VFMIG_QUERY_CQ,
	/*
	 * QUERY_QP: dump-side counterpart to UVERBS_METHOD_RESTORE_QP.
	 * Emit, for the user QP resolved through UVERBS_OBJECT_QP on the
	 * calling fd's ufile, the bytes a CRIU plugin needs to drive
	 * RESTORE_QP on the destination that have no standard query_qp /
	 * NLDEV surface: a struct mlx5_ib_restore_qp_req RESP_BLOB
	 * (byte-equal to the restore UHW), plus the create user_handle and
	 * create_flags. cap / qp_type / qp_state come from the standard
	 * query_qp verb + NLDEV, so they are not re-exported here. Only
	 * RC/UD user QPs are supported (matching RESTORE_QP); other types
	 * and kernel-mode QPs reject with -EOPNOTSUPP / -ENXIO.
	 */
	MLX5_IB_METHOD_VFMIG_QUERY_QP,
	/*
	 * QUERY_SRQ: dump-side query for a basic user SRQ. Emits a struct
	 * mlx5_ib_restore_srq_req RESP_BLOB and the create user_handle.
	 * XRC and tag-matching SRQs reject with -EOPNOTSUPP, kernel-mode
	 * SRQs with -ENXIO.
	 */
	MLX5_IB_METHOD_VFMIG_QUERY_SRQ,
};

/*
 * Two-pass call convention:
 *
 *  Pass 1 (sizing): pass META only. Kernel fills META; UAR_TABLE and
 *    BFREG_COUNT are absent (UA_OPTIONAL). Userspace reads
 *    meta.num_sys_pages and meta.total_num_bfregs from the result and
 *    allocates u32[num_sys_pages] and u32[total_num_bfregs] buffers.
 *
 *  Pass 2 (snapshot): pass META + UAR_TABLE + BFREG_COUNT, with the
 *    arrays sized exactly as learned from pass 1. Kernel snapshots
 *    bfregi->sys_pages[] and bfregi->count[] under bfregi->lock.
 *
 * The handler rejects with -EINVAL if the array buffer sizes don't
 * match the current ucontext shape, so racing a call against e.g. a
 * concurrent dynamic-UAR mmap is detectable rather than silently
 * truncating.
 */
enum mlx5_ib_vfmig_query_ucontext_attrs {
	MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_UAR_TABLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_BFREG_COUNT,
	MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_META,
};

/*
 * RESTORE_UCONTEXT consumes a snapshot previously emitted by
 * QUERY_UCONTEXT on a source ucontext (whose VHCA was then
 * SAVE_VHCA_STATE'd and LOAD_VHCA_STATE'd onto this destination VHCA)
 * and seeds the destination ucontext's bfregi->sys_pages[] verbatim,
 * skipping the per-slot ALLOC_UAR commands mlx5_ib_alloc_ucontext would
 * otherwise issue. This relies on the destination VHCA already holding
 * those FW UAR ids reserved as part of LOAD_VHCA_STATE.
 *
 * Preconditions (all enforced by the handler; -EINVAL on failure):
 *   1. ucontext was created with MLX5_IB_ALLOC_UCTX_VFMIG_RESTORE
 *      (so sys_pages[] is sentinel-INVALID and ready to be seeded), and
 *      lib_uar_dyn=false (v0 doesn't cover dynamic-UAR ucontexts).
 *   2. META cross-check: every shape-defining field must match what the
 *      destination's mlx5_ib_alloc_ucontext computed for THIS ucontext.
 *   3. UAR_TABLE length == num_sys_pages * sizeof(__u32); the static
 *      slots [0..num_static) must all be valid FW ids.
 *   4. BFREG_COUNT, if supplied, length == total_num_bfregs *
 *      sizeof(__u32), and v0 requires every entry zero (non-zero implies
 *      live QPs / claimed dyn UARs not yet rebuilt).
 *
 * On success sys_pages[] is seeded under bfregi->lock and
 * c->vfmig_restore_pending is cleared, so a second RESTORE on the same
 * ucontext fails precondition #1: exactly one RESTORE per ucontext.
 */
enum mlx5_ib_vfmig_restore_ucontext_attrs {
	MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_UAR_TABLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_BFREG_COUNT,
	MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_META,
};

/*
 * QUERY_DYN_UARS attribute IDs.
 *
 *   RECORDS: array of struct mlx5_ib_vfmig_dyn_uar_record. OPTIONAL --
 *            omit for the sizing pass. If supplied, its length must equal
 *            COUNT * sizeof(struct mlx5_ib_vfmig_dyn_uar_record).
 *   COUNT:   __u32. Kernel always writes the number of dynamic UARs held
 *            by this ucontext, so the sizing pass tells userspace how big
 *            RECORDS must be and the snapshot pass confirms it.
 *   META:    struct mlx5_ib_vfmig_ucontext_meta. OPTIONAL. Same contents
 *            as QUERY_UCONTEXT's META; the bfreg fields are zero for a
 *            dynamic-UAR ucontext.
 */
enum mlx5_ib_vfmig_query_dyn_uars_attrs {
	MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_RECORDS = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_COUNT,
	MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_META,
};

/*
 * RESTORE_DYN_UARS replays a QUERY_DYN_UARS snapshot onto a destination
 * lib_uar_dyn=true ucontext (opened with MLX5_IB_ALLOC_UCTX_VFMIG_RESTORE),
 * recreating each MLX5_IB_OBJECT_UAR uobject at its source handle and
 * mmap offset without issuing ALLOC_UAR (the FW UAR ids are already held
 * by the destination VHCA via LOAD_VHCA_STATE). Single-shot: it consumes
 * c->vfmig_restore_pending like RESTORE_UCONTEXT does.
 *
 *   RECORDS: array of struct mlx5_ib_vfmig_dyn_uar_record, length ==
 *            COUNT (from the QUERY_DYN_UARS sizing pass) * record size.
 */
enum mlx5_ib_vfmig_restore_dyn_uars_attrs {
	MLX5_IB_ATTR_VFMIG_RESTORE_DYN_UARS_RECORDS = (1U << UVERBS_ID_NS_SHIFT),
};

/*
 * Attrs for MLX5_IB_METHOD_VFMIG_QUERY_PD.
 *
 * The HANDLE is resolved via UVERBS_ATTR_IDR(UVERBS_OBJECT_PD,
 * UVERBS_ACCESS_READ): the calling fd's ufile-idr must own this PD.
 *
 *   RESP_BLOB  struct mlx5_ib_restore_pd_req (goes verbatim into the
 *              RESTORE_PD UHW tail at restore time). Carries the FW
 *              pdn; the handler leaves req.reserved / req.reserved2
 *              zero so the restore path's "must be 0" checks pass
 *              round-trip. The byte-equal contract lets CRIU plugin
 *              code memcpy in, memcpy out.
 *
 *   RESP_UID   __u32, the source PD's mpd->uid. Diagnostics only, not
 *              consumed by RESTORE_PD (which takes uid from the adopted
 *              ucontext's devx_uid) and not a dump-time gate: a non-zero
 *              uid is expected since the default libmlx5 ucontext runs
 *              under a DEVX uid, so the plugin records it for debugging
 *              rather than rejecting the dump.
 *
 * Both outs are MANDATORY: a CRIU plugin that ignores either at dump
 * time will produce an unrestorable image.
 */
enum mlx5_ib_vfmig_query_pd_attrs {
	MLX5_IB_ATTR_VFMIG_QUERY_PD_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_VFMIG_QUERY_PD_RESP_BLOB,
	MLX5_IB_ATTR_VFMIG_QUERY_PD_RESP_UID,
};

/*
 * Attrs for MLX5_IB_METHOD_VFMIG_QUERY_CQ.
 *
 * The HANDLE is resolved via UVERBS_ATTR_IDR(UVERBS_OBJECT_CQ,
 * UVERBS_ACCESS_READ): the calling fd's ufile-idr must own this CQ.
 * The four RESP_* outs together provide everything RESTORE_CQ consumes
 * for a user-mode mlx5 CQ:
 *
 *   RESP_BLOB         struct mlx5_ib_restore_cq_req, byte-equal to the
 *                     RESTORE_CQ UHW tail. Carries cqn, cqe_size,
 *                     buf_addr, db_addr; the handler leaves reserved /
 *                     reserved2 zero so the restore "must be 0" checks
 *                     pass round-trip.
 *   RESP_CQE          __u32, the source's ibcq->cqe (entries-1 in the
 *                     verbs convention). Goes into RESTORE_CQ's CQE.
 *   RESP_COMP_VECTOR  __u32, the source's mcq->mcq.vector.
 *   RESP_FLAGS        __u32, the source's cq->create_flags (subset of
 *                     IB_UVERBS_CQ_FLAGS_*).
 *
 * All four outs are MANDATORY: a CRIU plugin that ignores any of them
 * at dump time will produce an unrestorable image.
 */
enum mlx5_ib_vfmig_query_cq_attrs {
	MLX5_IB_ATTR_VFMIG_QUERY_CQ_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_BLOB,
	MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_CQE,
	MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_COMP_VECTOR,
	MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_FLAGS,
};

/*
 * Attrs for MLX5_IB_METHOD_VFMIG_QUERY_QP.
 *
 * The HANDLE is resolved via UVERBS_ATTR_IDR(UVERBS_OBJECT_QP,
 * UVERBS_ACCESS_READ): the calling fd's ufile-idr must own this QP.
 * The three RESP_* outs are the QP state with no standard query_qp /
 * NLDEV surface:
 *
 *   RESP_BLOB          struct mlx5_ib_restore_qp_req, byte-equal to the
 *                      RESTORE_QP UHW tail.
 *   RESP_USER_HANDLE   __u64, the source's ibqp->uobject->user_handle.
 *   RESP_CREATE_FLAGS  __u32, the source's qp->flags (IB_QP_CREATE_*).
 *
 * All outs are MANDATORY: a CRIU plugin that ignores any at dump time
 * will produce an unrestorable image.
 */
enum mlx5_ib_vfmig_query_qp_attrs {
	MLX5_IB_ATTR_VFMIG_QUERY_QP_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_BLOB,
	MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_USER_HANDLE,
	MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_CREATE_FLAGS,
	MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_SQ_PSN,
	MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_SQ_STATE,
};

/*
 * Attrs for MLX5_IB_METHOD_VFMIG_QUERY_SRQ.
 *
 * The HANDLE is resolved via UVERBS_ATTR_IDR(UVERBS_OBJECT_SRQ,
 * UVERBS_ACCESS_READ): the calling fd's ufile-idr must own this SRQ.
 *
 *   RESP_BLOB          struct mlx5_ib_restore_srq_req.
 *   RESP_USER_HANDLE   __u64, the source's SRQ uobject user_handle.
 */
enum mlx5_ib_vfmig_query_srq_attrs {
	MLX5_IB_ATTR_VFMIG_QUERY_SRQ_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_BLOB,
	MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_USER_HANDLE,
};

/*
 * Per-dynamic-UAR record exchanged across migration.
 *
 *   handle:      ufile->idr handle of the MLX5_IB_OBJECT_UAR uobject on
 *                the source ucontext (userspace's opaque UAR handle).
 *   uar_index:   FW UAR id (page_idx). Valid only against a destination
 *                VHCA whose state was imported via LOAD_VHCA_STATE.
 *   mmap_offset: libmlx5-wire-format mmap offset of the source
 *                rdma_user_mmap_entry (what libmlx5 passed to mmap()).
 *   alloc_type:  MLX5_IB_UAPI_UAR_ALLOC_TYPE_BF (write-combining) or
 *                MLX5_IB_UAPI_UAR_ALLOC_TYPE_NC (uncached).
 */
struct mlx5_ib_vfmig_dyn_uar_record {
	__u32	handle;
	__u32	uar_index;
	__aligned_u64 mmap_offset;
	__u8	alloc_type;
	__u8	reserved0[7];
};

/*
 * Ucontext create-time settings snapshotted by QUERY_UCONTEXT and
 * cross-checked by RESTORE_UCONTEXT. @devx_uid is the exception: it
 * carries the source ucontext's mlx5_ib_ucontext::devx_uid (0 =
 * non-DEVX) across the SAVE/LOAD seam as diagnostics only --
 * RESTORE_UCONTEXT logs a mismatch and continues rather than gating,
 * since the default libmlx5 ucontext auto-allocates a fresh DEVX uid
 * so source and dest uids differ by construction.
 * The layout is fixed wire ABI; reserved fields must be zero.
 */
/*
 * Optional RESP_SQ_PSN out of VFMIG_QUERY_QP: the QP's requester PSNs, read
 * from its live context in firmware. Everything the QP has sent has been
 * acknowledged -- a READ once its responses have arrived, since they carry
 * the PSNs the request reserved -- when last_acked_psn == next_send_psn - 1,
 * modulo 2^24, unless a send is held by RNR NAKs (see RESP_SQ_STATE).
 */
struct mlx5_ib_vfmig_qp_sq_psn {
	__u32	next_send_psn;
	__u32	last_acked_psn;
};

/*
 * Optional RESP_SQ_STATE out of VFMIG_QUERY_QP: the rest of the QP's
 * requester state, from the same firmware QUERY_QP as RESP_SQ_PSN, so
 * asking for both costs one command. An RNR NAK rewinds next_send_psn to
 * the NAKed PSN while the requester waits for the RNR timer, so the PSNs
 * alone cannot tell such a send from an idle QP. On ConnectX-7 such a
 * send leaves hw_sq_wqebb_counter behind sw_sq_wqebb_counter until it
 * completes, so a QP whose PSNs show nothing outstanding but whose two
 * counters differ still has a send in flight. The counters wrap at 2^16;
 * compare them only for equality. The retry counts do not move with
 * rnr_retry 7 (retry for ever). @reserved is zero.
 */
struct mlx5_ib_vfmig_qp_sq_state {
	__u32	ssn;
	__u16	hw_sq_wqebb_counter;
	__u16	sw_sq_wqebb_counter;
	__u8	retry_count;
	__u8	cur_retry_count;
	__u8	rnr_retry;
	__u8	cur_rnr_retry;
	__u32	reserved;
};

/*
 * MLX5_IB_VFMIG_UCTX_META_F_TDN: @tdn / @td_uid name the ucontext's
 * transport domain; pass them back with MLX5_IB_ALLOC_UCTX_VFMIG_ADOPT_TD.
 * Clear if the device has no transport domains, or from a kernel that
 * predates the field.
 */
enum mlx5_ib_vfmig_ucontext_meta_flags {
	MLX5_IB_VFMIG_UCTX_META_F_TDN = 1 << 0,
};

struct mlx5_ib_vfmig_ucontext_meta {
	__u32	num_static_sys_pages;
	__u32	num_sys_pages;
	__u32	num_dyn_bfregs;
	__u32	num_low_latency_bfregs;
	__u32	total_num_bfregs;
	__u32	tdn;
	__aligned_u64 lib_caps;
	__u8	lib_uar_4k;
	__u8	lib_uar_dyn;
	__u8	cqe_version;
	__u8	flags;
	__u16	td_uid;
	__u16	devx_uid;
};

#endif
