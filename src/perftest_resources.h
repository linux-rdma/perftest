/*
 * Copyright (c) 2009 Mellanox Technologies Ltd.  All rights reserved.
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
 *
 * Author: Ido Shamay <idos@dev.mellanox.co.il>
 *
 * Description :
 *
 *  This API gathres the Socket interface methods for all perftest benchmarks
 *  and can be used for any benchmark for IB.
 *  It passes messages between 2 end points through sockets interface methods,
 *  while passing the rellevant information for the IB entities.
 *
 * Methods :
 *
 *  ctx_get_local_lid  - Receives the Local id from the subnet manager.
 *  ctx_client_connect - Connects the client through sockets interface.
 *  ctx_server_connect - Connects the Server to client through sockets.
 *  ctx_hand_shake     - Passes the data between 2 end points machines.
 *  ctx_print_pingpong_data - Prints the data that was passed.
 *  ctx_close_connection    - Closing the sockets interface.
 */

#ifndef PERFTEST_RESOURCES_H
#define PERFTEST_RESOURCES_H

#include <infiniband/verbs.h>
#if defined(HAVE_MLX5DV)
#include <infiniband/mlx5dv.h>
#endif
#if defined(HAVE_HNSDV)
#include <infiniband/hnsdv.h>
#endif
#include <rdma/rdma_cma.h>
#include <stdint.h>
#if defined(__FreeBSD__)
#include <infiniband/byteswap.h>
#else
#include <byteswap.h>
#endif
#include <math.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <fcntl.h>
#include <string.h>
#include <errno.h>
#include "perftest_parameters.h"

#ifdef HAVE_CUDA
/* Forward declaration for GPU validation context */
struct ValidationContext;
#endif

#include "numa_loader.h"

#define NUM_OF_RETRIES		(10)

/* Outstanding reads for "read" verb only. */
#define MAX_SEND_SGE		(1)
#define MAX_RECV_SGE		(1)
#define CTX_POLL_BATCH		(16)
#define CTX_POLL_BATCH_INTENSE	(64)
#define CQE_POLL_INTENSE_NUM_QPS_THRESHOLD		(2048)
#define CQE_POLL_INTENSE_MSG_SIZE_THRESHOLD		(8192)
#define PL			(1)
#define ATOMIC_ADD_VALUE	(1)
#define ATOMIC_SWAP_VALUE	(0)
#define MIN_RNR_TIMER		(12)


/* Space for GRH when we scatter the packet in UD. */
#define PINGPONG_SEND_WRID	(60)
#define PINGPONG_RDMA_WRID	(3)
#define PINGPONG_READ_WRID	(1)
#define PINGPONG_ATOMIC_WRID	(22)
#define DEFF_QKEY		(0x11111111)

#define ERROR_MSG_SIZE (128)

#ifdef HAVE_XRCD
#define SERVER_FD "/tmp/xrc_domain_server"
#define CLIENT_FD "/tmp/xrc_domain_client"
#endif

/* Vendors IDs */
#define MLNX_VENDOR_ID 0x02c9

#define NOTIFY_COMP_ERROR_SEND(wc,scnt,ccnt)                     											\
	{ fprintf(stderr," Completion with error at client\n");      											\
	  fprintf(stderr," Failed status-%s (%d): wr_id %d syndrom 0x%x\n",      								\
	          ibv_wc_status_str(wc.status),wc.status,(int) wc.wr_id,wc.vendor_err);      					\
	  fprintf(stderr," scnt=%lu, ccnt=%lu\n",scnt, ccnt); }

#define NOTIFY_COMP_ERROR_RECV(wc,rcnt)                     											    \
	{ fprintf(stderr," Completion with error at server\n");      											\
	  fprintf(stderr," Failed status-%s (%d): wr_id %d syndrom 0x%x\n",      								\
	          ibv_wc_status_str(wc.status),wc.status,(int) wc.wr_id,wc.vendor_err);      					\
	  fprintf(stderr," rcnt=%lu\n",rcnt); }

#define NOTIFY_COMP_FLAGS_MISMATCH_SEND(wc,flag,scnt,ccnt)                     									\
	{ fprintf(stderr," Completion with wc_flags mismatch at client\n");      									\
	  fprintf(stderr," Failed wr_id %d flag: 0x%x (should contain 0x%x)\n", (int)wc.wr_id, wc.wc_flags, flag);	\
	  fprintf(stderr, "scnt=%lu, ccnt=%lu\n",scnt, ccnt); }

#define NOTIFY_COMP_FLAGS_MISMATCH_RECV(wc,flag,rcnt)                     										\
	{ fprintf(stderr," Completion with wc_flags mismatch at server\n");      									\
	  fprintf(stderr," Failed wr_id %d flag: 0x%x (should contain 0x%x)\n", (int)wc.wr_id, wc.wc_flags, flag);	\
	  fprintf(stderr," rcnt=%lu\n",rcnt); }

/* Peers older than this leave the immediate data value unset, so a receiver has
 * nothing to compare against and must not verify its content. */
#define MIN_VERSION_IMM_DATA_VERIFY (6.31)
#define IMM_DATA_VERIFIABLE(user_param) \
	(atof((user_param)->rem_version) >= MIN_VERSION_IMM_DATA_VERIFY)

#define NOTIFY_COMP_IMM_MISMATCH_RECV(wc,expected,rcnt)                     									\
	{ fprintf(stderr," Completion with immediate data mismatch at server\n");      								\
	  fprintf(stderr," Failed wr_id %d immediate: 0x%x (should be 0x%x)\n", (int)wc.wr_id, be32toh(wc.imm_data), be32toh(expected));	\
	  fprintf(stderr," rcnt=%lu\n",rcnt); }

/* Macro to determine packet size in case of UD. The UD addition is for the GRH . */
#define SIZE(type,size,valid) ((type == UD && valid) ? (size + UD_ADDITION) : (size))

/* Macro to define the buffer size (according to "Nahalem" chip set).
 * for small message size (under 4K) , we allocate 4K buffer , and the RDMA write
 * verb will write in cycle on the buffer. this improves the BW in "Nahalem" systems.
 */
#define BUFF_SIZE(size,cycle_buffer) ((size < cycle_buffer) ? (cycle_buffer) : (size))

/* UD addition to the buffer. */
#define IF_UD_ADD(type,cache_line_size) ((type == UD) ? (cache_line_size) : (0))

#define ROUND_UP(value, alignment) (((value) % (alignment) == 0) ?  \
		(value) : ((alignment) * ((value) / (alignment) + 1)))

/* Macro that defines the address where we write in RDMA.
 * If message size is smaller then CACHE_LINE size then we write in CACHE_LINE jumps.
 */
#define INC(size, cache_line_size) ((size > cache_line_size) ? \
		ROUND_UP(size, cache_line_size) : (cache_line_size))

#define MSG_SZ_2_EXP(size) ((log(size)) / (log(2)))

#define MASK_IS_SET(mask, attr)      (((mask)&(attr))!=0)

#define MAX(a, b) \
	({ \
		typeof(a) _a = (a); \
		typeof(b) _b = (b); \
		_a > _b ? _a : _b; \
	})

#define MIN(a, b) \
	({ \
		typeof(a) _a = (a); \
		typeof(b) _b = (b); \
		_a < _b ? _a : _b; \
	})

/*
 * Unique WR ID is of the following format:
 * |7        6|5        4|3               0|
 * +----------+----------+-----------------+
 * | Reserved | QP Index |    WR Index     |
 * +----------+----------+-----------------+
 * WR Index: Index of WR in perftest wr arrays.
 * QP Index: Perftest QP index (not QP num) on which the WR is sent or received.
 */
#define WR_INDEX_OFFSET		0
#define WR_INDEX_MASK		0xFFFFFFFF
#define WR_ID_QP_INDEX_OFFSET	32
#define WR_ID_QP_INDEX_MASK	0xFFFF

static inline uint32_t get_wr_index(uint64_t wr_id)
{
	return wr_id & WR_INDEX_MASK;
}

static inline uint16_t get_wr_id_qp_index(uint64_t wr_id)
{
	return (wr_id >> WR_ID_QP_INDEX_OFFSET) & WR_ID_QP_INDEX_MASK;
}

static inline uint64_t build_wr_id(uint32_t wr_index, uint16_t qp_index)
{
	return ((uint64_t)wr_index) | ((uint64_t)qp_index << WR_ID_QP_INDEX_OFFSET);
}

/******************************************************************************
 * Perftest resources Structures and data types.
 ******************************************************************************/

/* Represents RDMA CM node with needed information */
struct cma_node {
	struct rdma_cm_id *cma_id;
	uint32_t remote_qpn;
	uint32_t remote_qkey;
	int id;
	int connected;
};

/* Represents RDMA CM management needed information */
struct cma {
	struct rdma_event_channel* channel;
	struct rdma_addrinfo* rai;
	struct cma_node* nodes;
	int connection_index;
	int connects_left;
	int disconnects_left;
};

/* Dynamic CQE polling configuration */
struct dyn_cqe_poll_config {
	uint16_t min;
	uint16_t max;
	uint16_t stabilize;
	double threshold;
};

/* Dynamic CQE polling state */
struct dyn_poll_state {
	uint16_t curr_size;
	int stable_iters;
	int last_ne;
};

/* Helper structure to hold dynamic polling context */
struct dyn_poll_ctx {
	struct dyn_cqe_poll_config config;
	struct dyn_poll_state state;
	int stabilization_iters;
};

struct pingpong_context {
	struct cma cma_master;
	struct rdma_event_channel		*cm_channel;
	struct rdma_cm_id			*cm_id_control;
	struct rdma_cm_id			*cm_id;
	struct ibv_context			*context;
	#ifdef HAVE_AES_XTS
	struct mlx5dv_dek			**dek;
	#endif
	#ifdef HAVE_SIG_OFFLOAD
	struct mlx5dv_sig_block_domain *domain;
	struct mlx5dv_sig_t10dif *t10dif_sig;
	#endif
	struct ibv_comp_channel			*recv_channel;
	struct ibv_comp_channel			*send_channel;
	struct ibv_pd				*pd;
	#ifdef HAVE_TD_API
	struct ibv_td				*td;
	#endif
	struct ibv_pd				*pad;
	struct ibv_mr				**mr;
	uint64_t				*mr_addr_offset;	/* Per MR: MR address minus buffer address (--mr_iova) */
	struct ibv_mr				*null_mr;
	struct ibv_cq				*send_cq;
	struct ibv_cq				*recv_cq;
	#ifdef HAVE_CQ_EX
	int (*poll_cq)(struct ibv_cq *cq, int num_entries,
		       struct ibv_wc *wc, uint32_t fields);
	#endif
	void					**buf;
	struct ibv_ah				**ah;
	struct ibv_qp				**qp;
	#ifdef HAVE_IBV_WR_API
	struct ibv_qp_ex			**qpx;
	int (*new_post_send_work_request_func_pointer) (struct pingpong_context *ctx, int index,
		struct perftest_parameters *user_param);
	#endif
	#ifdef HAVE_MLX5DV
	struct mlx5dv_mkey			**mkey;
	struct mlx5dv_qp_ex			**dv_qp;
	#endif
	struct ibv_srq				*srq;
	struct ibv_sge				*sge_list;
	struct ibv_sge				*recv_sge_list;
	struct ibv_sge				*atomic_sge_list;
	struct ibv_send_wr			*wr;
	struct ibv_recv_wr			*rwr;
	uint64_t				size;
	uint64_t				*my_addr;
	uint64_t				*rx_buffer_addr;
	uint64_t				*rem_addr;
	uint32_t 				*rem_qpn;
	uint64_t				buff_size;
	uint64_t				send_qp_buff_size;
	uint64_t				flow_buff_size;
	int					tx_depth;
	uint64_t				*scnt;
	uint64_t				*ccnt;
	uint32_t				*r_dctn;
	uint32_t				*dci_stream_id;
	int 					dek_number;
	uint32_t                                *ctrl_buf;
	uint32_t                                *credit_buf;
	struct ibv_mr                           *credit_mr;
	struct ibv_sge                          *ctrl_sge_list;
	struct ibv_send_wr                      *ctrl_wr;
	int                                     send_rcredit;
	int                                     credit_cnt;
	int					cache_line_size;
	int					cycle_buffer;
	int					rposted; /* Initial receive WRs per active QP */
	int					active_recv_qps; /* 0: no ownership policy */
	#ifdef HAVE_XRCD
	struct ibv_xrcd				*xrc_domain;
	int 					fd;
	#endif
	struct memory_ctx			*memory;
	#ifdef HAVE_REG_MR_EX
	struct ibv_dmah				*dmah;
	#endif
	uint64_t					payload_size;
	int					*current_send_buffer_offset;
	int					*current_remote_recv_offset;
	uint64_t				tail_markers_offset;    /* Offset to tail markers (64-byte aligned) */
	uint64_t				recv_slots_offset;      /* Offset to recv slots (64-byte aligned) */
	uint64_t				atomic_returns_offset;  /* Offset to atomic return values area (64-byte aligned) */
	#ifdef HAVE_CC_UNPROTECTED_ALLOC
	struct ibv_buf				**ibv_buf;
	#endif
	/* Synchronous validation: fill seed and the receiver reference buffer */
	uint32_t	 			data_validation_hint;
	void					**validation_buf;
};

/* Translate a pointer into buffer mr_index to the address used in WRs and
 * advertised to the peer. Differs from the pointer only with --mr_iova.
 */
static inline uint64_t buf_to_mr_addr(struct pingpong_context *ctx, int mr_index, const void *ptr)
{
	uint64_t addr = (uintptr_t)ptr;

	if (ctx->mr_addr_offset)
		addr += ctx->mr_addr_offset[mr_index];
	return addr;
}

 struct pingpong_dest {
	int 				lid;
	int 				out_reads;
	int 				qpn;
	int 				psn;
	unsigned			rkey;
	unsigned long long		vaddr;
	unsigned long long		tail_markers_vaddr;
	union ibv_gid			gid;
	unsigned			srqn;
	int				gid_index;
 };

/******************************************************************************
 * Perftest resources Methods and interface utilitizes.
 ******************************************************************************/

/* check_add_port
 *
 * Description : Creating a service struct from a given port and servername.
 *
 * Parameters :
 *	service - an empty char** to contain the service name.
 *  port - The selected port on which the server will listen.
 *  hints - The requested ai_* params for the connection.
 *  res - Holds the result.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int check_add_port(char **service,int port,
				   const char *servername,
				   struct addrinfo *hints,
				   struct addrinfo **res);

/* sockaddr_set_port
 *
 * Description : Initialize port for given sockaddr structure
 *
 * Parameters :
 *	service - an empty char** to contain the service name.
 *  port - The selected port on which the server will listen.
 *  sin - sockaddr params for the connection.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int sockaddr_set_port(struct sockaddr *sin,int port);

/* ctx_find_dev
 *
 * Description : Returns the device corresponding to ib_devname
 *	or the first one found , in case ib_devname == NULL.
 *	Also sets the actual device name selected.
 *
 * Parameters :
 *
 *	ib_devname - The name of the device requested or NULL for the first one.
 *
 * Return Value : the device or NULL in case of failure.
 */
struct ibv_device* ctx_find_dev(char **ib_devname);

/* set_process_affinity
 *
 * Description : Set the affinity to specific CPU cores or NUMA node.
 *               Sets user_param->current_numa to the NUMA node we bound to.
 *
 * Parameters :
 *
 *	dev_path    - The path to the device (for auto-detect).
 *	user_param  - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int set_process_affinity(const char *dev_path, struct perftest_parameters *user_param);

/* NUMA node of an IB device, read from <ibdev_path>/device/numa_node.
 * Returns -1 when it is unknown. */
int get_device_numa_node(const char *dev_path);

/* ctx_open_device
 *
 * Description : Open context for the device ib_dev
 *  and returns pointer to the context , in case
 *  of can't open a context the functions return NULL.
 *
 * Parameters :
 *
 *  ib_dev - The device to open context for.
 * 	user_param - the perftest parameters.
 *
 * Return Value : the context or NULL in case of failure.
 */
struct ibv_context* ctx_open_device(struct ibv_device *ib_dev,
					struct perftest_parameters *user_param);

/* create_rdma_resources
 *
 * Description : Creates the rdma_cm_id and rdma_channel for the rdma_cm QPs.
 *
 * Parameters :
 *	ctx - Resources sructure.
 * 	user_param - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int create_rdma_resources(struct pingpong_context *ctx,
                          struct perftest_parameters *user_param);

/* destroy_rdma_resources
 *
 * Description : Destroys the rdma_cm_id and rdma_channel for the rdma_cm QPs.
 *
 * Parameters :
 *	ctx - Resources sructure.
 * 	user_param - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int destroy_rdma_resources(struct pingpong_context *ctx,
                          struct perftest_parameters *user_param);

/* alloc_ctx
 *
 * Description : allocate all perftest resources.
 *
 * Parameters :
 *	ctx - Resources sructure.
 * 	user_param - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int alloc_ctx(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* dealloc_ctx
 *
 * Description : Deallocate the perftest allocated arrays only.
 *
 * Parameters :
 *	ctx - Resources sructure.
 * 	user_param - the perftest parameters.
 */
void dealloc_ctx(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* destroy_ctx
 *
 * Description : Deallocate all perftest resources.
 *
 * Parameters :
 *	ctx - Resources sructure.
 * 	user_param - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int destroy_ctx(struct pingpong_context *ctx,
				struct perftest_parameters *user_param);

/* verify_params_with_device_context
 *
 * Description :
 * 		Verify user params that require information from the ibv_context
 *
 * Parameters :
 *	context - ibv_context
 * 	user_param - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int verify_params_with_device_context(struct ibv_context *ctx,
				      struct perftest_parameters *user_param);


/* ctx_init
 *
 * Description :
 * 		Creates all the test resources.
 *		It creates Buffer, PD, MR, CQ QPs and moves the QPs to INIT.
 *
 * Parameters :
 *	ctx - An empty resources sructure to fill inside the resources.
 * 	user_param - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 */
int ctx_init(struct pingpong_context *ctx,struct perftest_parameters *user_param);

#ifdef HAVE_AES_XTS
/* set_valid_cred
 *
 * Description :
 * 		Read the credentials from a file that the user wrote them in
 * 		and assign the credentials to the array that is given to the function.
 *
 * Parameters:
 *  dst - Array to put the cred in.
 *  user_param  - The perftest parameters.
 * Return Value : SUCCESS, FAILURE
 */
int set_valid_cred(char *dst, struct perftest_parameters *user_param);

/* set_valid_dek
 *
 * Description :
 * 		Calls a script that generate data encryption key
 * 		and assign the data encryption key value to dst.
 *
 * Parameters:
 *  dst - Array to put the data encryption key in.
 *  user_param  - The perftest parameters.
 * Return Value : SUCCESS, FAILURE
 */
int set_valid_dek(char *dst, struct perftest_parameters *user_param);
#endif

/* ctx_qp_create.
 *
 * Description :
 *
 *	Creates a QP , according to the attributes given in param.
 *	The relevent attributes are tx_depth,rx_depth,inline_size and connection_type.
 *
 * Parameters :
 *
 *	ctx - QP context.
 *	user_param  - The perftest parameters.
 *	qp_index   - The qp number to create.
 *
 * Return Value : Adress of the new QP.
 */
struct ibv_qp* ctx_qp_create(struct pingpong_context *ctx,
			struct perftest_parameters *user_param, int qp_index);

/* ctx_modify_qp_to_init.
 *
 * Description :
 *
 *	Modifies the given QP to INIT state , according to attributes in param.
 *  The relevent attributes are ib_port, connection_type and verb.
 *
 * Parameters :
 *
 *	qp     - The QP that will be moved to INIT.
 *	user_param  - The perftest parameters.
 *	qp_index   - The qp number to create.
 *
 * Return Value : SUCCESS, FAILURE.
 *
 */
int ctx_modify_qp_to_init(struct ibv_qp *qp,struct perftest_parameters *user_param, int qp_index);

/* ctx_connect.
 *
 * Description :
 *
 *	Modifies the given QP to RTR and then RTS states, given it's transport type and feature.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *  dest    - pingpong_dest struct of the remote side.
 *	user_param  - user_parameters struct for this test.
 *  my_dest - pingpong_dest struct of this side.
 *
 * Return Value : SUCCESS, FAILURE.
 *
 */
int ctx_connect(struct pingpong_context *ctx,
				struct pingpong_dest *dest,
				struct perftest_parameters *user_param,
				struct pingpong_dest *my_dest);

/* ctx_set_send_regwqes.
 *
 * Description :
 *
 *	Prepare the regular send work request templates for all QPs
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 *  rem_dest   - pingpong_dest struct of the remote side.
 *
 */
void ctx_set_send_reg_wqes(struct pingpong_context *ctx,
					   struct perftest_parameters *user_param,
					   struct pingpong_dest *rem_dest);

					   /* ctx_set_send_wqes_data_val_write.
 *
 * Description :
 *
 *  Prepare send work request templates for WRITE data validation.
 *  Sets up Data WR (RDMA WRITE) and Atomic WR (FETCH_AND_ADD).
 *
 * Parameters :
 *
 *  ctx        - Test Context.
 *  user_param - user_parameters struct for this test.
 *  rem_dest   - pingpong_dest struct of the remote side.
 *
 */
void ctx_set_send_wqes_data_val_write(struct pingpong_context *ctx,
	struct perftest_parameters *user_param,
	struct pingpong_dest *rem_dest);

/* ctx_set_send_wqes_data_val_read.
*
* Description :
*
*  Prepare send work request templates for READ data validation.
*  Sets up Data WR (RDMA READ) and Atomic WR (FETCH_AND_ADD).
*
* Parameters :
*
*  ctx        - Test Context.
*  user_param - user_parameters struct for this test.
*  rem_dest   - pingpong_dest struct of the remote side.
*
*/
void ctx_set_send_wqes_data_val_read(struct pingpong_context *ctx,
   struct perftest_parameters *user_param,
   struct pingpong_dest *rem_dest);

/* ctx_set_send_wqes.
 *
 * Description :
 *
 *	Prepare the send work request templates for all QPs
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 *  rem_dest   - pingpong_dest struct of the remote side.
 *
 */
void ctx_set_send_wqes(struct pingpong_context *ctx,
					   struct perftest_parameters *user_param,
					   struct pingpong_dest *rem_dest);


/* ctx_set_recv_wqes.
 *
 * Description :
 *
 *	Prepare the receives work request templates for all QPs in SEND and
 *	WRITE_IMM receive test.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 *
 */
int ctx_set_recv_wqes(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* ctx_alloc_credit
 *
 * Description :
 *
 * 	Allocate resources to support the credit exchange mechanism,
 * 	which allows ib_send_bw to work with iWARP
 *
 * Parameters :
 *
 *	ctx        - test context
 *  	user_param - user parameters struct for this test
 *  	my_dest    - pingpong_dest struct of the this side
 *
 *  	my_dest is updated to store the credit buf vaddr and rkey
 *  	which need to be exchanged with the remote side
 *  	to enable RDMA WRITE op
 */
int ctx_alloc_credit(struct pingpong_context *ctx,
				struct perftest_parameters *user_param,
				struct pingpong_dest *my_dest);
/* ctx_set_credit_wqes
 *
 * Description :
 *
 * 	Prepare the send credit work request templates for all QPs
 * 	RDMA WRITE op is used for sending credit
 * 	Credit exchange is necessary for ib_send_bw to work with iWARP
 *
 * Parameters :
 *
 *	ctx        - test context
 *  	user_param - user parameters struct for this test
 *  	rem_dest   - pingpong_dest struct of the remote side.
 */
int ctx_set_credit_wqes(struct pingpong_context *ctx,
				struct perftest_parameters *user_param,
				struct pingpong_dest *rem_dest);

/* validate_data
 *
 * Description :
 *
 * Data validation thread function that runs in parallel with the main test.
 * Validates received data against sent buffers continuously.
 *
 * Parameters :
 *
 *	arg - Pointer to pingpong_context (passed as void* for pthread)
 *
 * Return Value : NULL
 */
 void* validate_data(void* arg);

/* run_iter_bw.
 *
 * Description :
 *
 *	The main testing method in BW tests.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 *
 */
int run_iter_bw(struct pingpong_context *ctx,struct perftest_parameters *user_param);
int run_iter_bw_dv(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* run_iter_bw_infinitely
 *
 * Description :
 *
 *	Infinite BW method, that prints BW every 5 seconds and never stops.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 *
 */
int run_iter_bw_infinitely(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* run_iter_bw_infinitely_server
 *
 * Description :
 *
 *	Infinite on SEND server BW method, will not print anything and will post receive wqes for each incoming packet.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 *
 */
int run_iter_bw_infinitely_server(struct pingpong_context *ctx, struct perftest_parameters *user_param);

/* run_iter_bw_server.
 *
 * Description :
 *
 *	The main testing method for Receiver in SEND test.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 *
 */
int run_iter_bw_server(struct pingpong_context *ctx, struct perftest_parameters *user_param);

/* run_iter_bi.
 *
 * Description :
 *
 *	The main testing method for bidirrectional.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 *
 */
int run_iter_bi(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* run_iter_lat_write
 *
 * Description :
 *
 *  This is the latency test function for WRITE verb.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 */
int run_iter_lat_write(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* run_iter_lat_write_imm
 *
 * Description :
 *
 *  This is the latency test function for WRITE_IMM verb.
 *
 * Parameters :
 *
 *	ctx     - Test Context.
 *	user_param  - user_parameters struct for this test.
 */
int run_iter_lat_write_imm(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* run_iter_lat_write_infinitely
 *
 * Description :
 *
 *  Runs WRITE latency indefinitely, reporting every duration interval.
 *
 * Parameters :
 *
 *	ctx         - Test Context.
 *	user_param  - user_parameters struct for this test.
 */
int run_iter_lat_write_infinitely(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* run_iter_lat_write_imm_infinitely
 *
 * Description :
 *
 *  Runs WRITE_IMM latency indefinitely, reporting every duration interval.
 *
 * Parameters :
 *
 *	ctx         - Test Context.
 *	user_param  - user_parameters struct for this test.
 */
int run_iter_lat_write_imm_infinitely(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* run_iter_lat
 *
 * Description :
 *
 *  This is the latency test function for READ or ATOMIC verb latency tests.
 *
 * Parameters :
 *
 *  ctx     - Test Context.
 *  user_param  - user_parameters struct for this test.
 */
int run_iter_lat(struct pingpong_context *ctx,struct perftest_parameters *user_param);

/* run_iter_lat_send
 *
 * Description :
 *
 *  This is the latency test function for SEND verb latency test.
 *
 * Parameters :
 *
 *  ctx     - Test Context.
 *  user_param  - user_parameters struct for this test.
 */
int run_iter_lat_send(struct pingpong_context *ctx, struct perftest_parameters *user_param);

/* run_iter_lat_burst
 *
 * Description :
 *
 *  This is the latency test function for SEND verb latency test in burst mode
 *
 * Parameters :
 *
 *  ctx     - Test Context.
 *  user_param  - user_parameters struct for this test.
 */

int run_iter_lat_burst(struct pingpong_context *ctx, struct perftest_parameters *user_param);

/* run_iter_lat_burst_server
 *
 * Description :
 *
 *  This is the latency test function for server side latency test in burst mode
 *
 * Parameters :
 *
 *  ctx     - Test Context.
 *  user_param  - user_parameters struct for this test.
 */

int run_iter_lat_burst_server(struct pingpong_context *ctx, struct perftest_parameters *user_param);

/* ctx_get_local_lid .
 *
 * Description :
 *
 *  This method find and returns the local Id in IB subnet manager of
 *  the selected port and HCA given.The lid identifies the port.
 *
 * Parameters :
 *
 *  context - the context of the HCA device.
 *  ib_port - The port of the HCA (1 or 2).
 *
 * Return Value : The Lid itself. (No error values).
 */
uint16_t ctx_get_local_lid(struct ibv_context *context, int ib_port);

enum poll_wc_fields {
	POLL_WC_OPCODE = 1 << 0,
	POLL_WC_FLAGS = 1 << 1,
	POLL_WC_IMM_DATA = 1 << 2,
	POLL_WC_QP_NUM = 1 << 3,
	POLL_WC_SLID = 1 << 4,
	POLL_WC_SL = 1 << 5,
	POLL_WC_DLID_PATH_BITS = 1 << 6,
	POLL_WC_BYTE_LEN = 1 << 7,
};

static __inline int ctx_poll_cq_fields(struct pingpong_context *ctx,
				       struct ibv_cq *cq, int num_entries,
				       struct ibv_wc *wc, uint32_t fields)
{
#ifdef HAVE_CQ_EX
	return ctx->poll_cq(cq, num_entries, wc, fields);
#else
	return ibv_poll_cq(cq, num_entries, wc);
#endif
}

static __inline int ctx_poll_cq(struct pingpong_context *ctx,
				struct ibv_cq *cq, int num_entries,
				struct ibv_wc *wc)
{
	return ctx_poll_cq_fields(ctx, cq, num_entries, wc, 0);
}

/* ctx_notify_events
 *
 * Description : Prepare the test to work with events instead of polling the CQ.
 *	This is the way to work in un interipted mode.
 *
 * Parameters :
 *  channel - (Mandotory) the created event channel.
 *
 * Return Value : SUCCESS, FAILURE.
 */
static __inline int ctx_notify_events(struct ibv_comp_channel *channel)
{

	struct ibv_cq       *ev_cq;
	void                *ev_ctx;

	if (ibv_get_cq_event(channel,&ev_cq,&ev_ctx)) {
		fprintf(stderr, "Failed to get cq_event\n");
		return 1;
	}

	//coverity[uninit_use_in_call]
	ibv_ack_cq_events(ev_cq,1);

	if (ibv_req_notify_cq(ev_cq, 0)) {
		fprintf(stderr, "Couldn't request CQ notification\n");
		return 1;
	}
	return 0;
}

static __inline void increase_rem_addr(struct ibv_send_wr *wr,int size,uint64_t scnt,uint64_t prim_addr,VerbType verb, int cache_line_size, int cycle_buffer)
{
	if (verb == ATOMIC)
		wr->wr.atomic.remote_addr += INC(size,cache_line_size);

	else
		wr->wr.rdma.remote_addr += INC(size,cache_line_size);

	if ( ((scnt+1) % (cycle_buffer/ INC(size,cache_line_size))) == 0) {

		if (verb == ATOMIC)
			wr->wr.atomic.remote_addr = prim_addr;

		else
			wr->wr.rdma.remote_addr = prim_addr;
	}
}

/*
 * Block until any event (send or receive) is available, and rearm the
 * appropriate completion channel.
 */
static __inline int ctx_notify_send_recv_events(struct pingpong_context *ctx,
		const struct perftest_parameters *params)
{
	fd_set rfds;
	int nfds = MAX(ctx->recv_channel->fd, ctx->send_channel->fd) + 1;
	int ret;

	do {
		if (params->test_type == DURATION && params->state == END_STATE)
			return SUCCESS;

		FD_ZERO(&rfds);
		FD_SET(ctx->recv_channel->fd, &rfds);
		FD_SET(ctx->send_channel->fd, &rfds);
		ret = select(nfds, &rfds, NULL, NULL, NULL);
	} while (ret == -1 && errno == EINTR);

	if (ret == -1) {
		fprintf(stderr, "Failed to get completion events: %s\n",
			strerror(errno));
		return FAILURE;
	}

	if (FD_ISSET(ctx->recv_channel->fd, &rfds) &&
	    ctx_notify_events(ctx->recv_channel)) {
		fprintf(stderr,"Failed to notify receive events to CQ\n");
		return FAILURE;
	}

	if (FD_ISSET(ctx->send_channel->fd, &rfds) &&
	    ctx_notify_events(ctx->send_channel)) {
		fprintf(stderr,"Failed to notify send events to CQ\n");
		return FAILURE;
	}

	return SUCCESS;
}

/* increase_loc_addr.
 *
 * Description :
 * 	Increases the local address in all verbs ,
 *  (at least 64 CACHE_LINE size) , so that the system will be a able to cahce the data
 *  in an orginzed way.
 *
 * Parameters :
 *		sg - The scatter element of the wqe.
 *		size - size of the message to send.
 *		rcnt - The ammount of post_send or post_receive we called.
 *		prim_addr - The address of the original buffer.
 *		server_is_ud - Indication to weather we are in UD mode.
 */
static __inline void increase_loc_addr(struct ibv_sge *sg,int size,uint64_t rcnt,uint64_t prim_addr,int server_is_ud, int cache_line_size, int cycle_buffer)
{
	sg->addr  += INC(size,cache_line_size);

	if ( ((rcnt+1) % (cycle_buffer/ INC(size,cache_line_size))) == 0 )
		sg->addr = prim_addr;

}

/* catch_alarm.
 *
 * Description :
 * 	Signal catcher for duration feature.
 *  run_iter_bw in start will set it to triger at MARGIN (parameter), it will then start counting packets
 *  and triger it back to SAMPLE TIME, in that time the test will count packets and completion and
 *  will calculate BW accordingley.
 *
 */
void catch_alarm(int sig);

void check_alive(int sig);

void print_bw_infinite_mode();

/* handle_signal_print_thread
*
* Description :
* 	Handle thread creation for printing data in run_infinitely mode
**/
void *handle_signal_print_thread(void* duration);

int perform_warm_up(struct pingpong_context *ctx,struct perftest_parameters *user_param);

#if defined (HAVE_PACKET_PACING)
int check_packet_pacing_support(struct pingpong_context *ctx);
#endif

int create_reg_qp_main(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, int i);

int create_qp_main(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, int i);

int modify_qp_to_init(struct pingpong_context *ctx,
        struct perftest_parameters *user_param, int qp_index);


/* create_single_mr
 *
 * Description :
 *
 *	Creates a single MR for a specific QP index.
 *
 *	Parameters :
 *      	ctx - Resources sructure.
 *		user_param - the perftest parameters.
 *		qp_index  - QP index to register a MR
 *
 * Return Value : SUCCESS, FAILURE.
 *
 */
int create_single_mr(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, int qp_index);

/* create_mr
 *
 * Description :
 *
 *	Creates Memory Regions for the test.
 *	Takes into consideration all user parameters and test type.
 *
 *	Parameters :
 *      	ctx - Resources sructure.
 *		user_param - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 *
 */
int create_mr(struct pingpong_context *ctx,
		struct perftest_parameters *user_param);

/* create_data_validation_reference_buffer
 *
 * Description :
 *
 *	Creates a memory buffer to be used for data validation scenarios.
 *	Takes into consideration all user parameters and test type.
 *
 *	Parameters :
 *			ctx - Resources sructure.
 *			user_param - the perftest parameters.
 *
 * Return Value : SUCCESS, FAILURE.
 *
 */
int create_data_validation_reference_buffer(struct pingpong_context *ctx,
	struct perftest_parameters *user_param);

/* alloc_hugapage_region
 *
 * Description :
 *
 *	Creates hugepage memory Regions for the test.
 *
 *	Parameters :
 *      	ctx - Resources sructure.
 *
 * Return Value : SUCCESS, FAILURE.
 *
 */
int alloc_hugepage_region (struct pingpong_context *ctx, int qp_index);

/* run_iter_fs_rate
 *
 * Description :
 *
 *	The main testing method for Flow steering creation
 *
 * Parameters :
 *
 *	ctx		- Test Context.
 *	user_param	- user_parameters struct for this test.
 *
 */
int run_iter_fs(struct pingpong_context *ctx, struct perftest_parameters *user_param);

/* rdma_cm_allocate_nodes:
*
* Description:
*
*    Allocates RDMA CM nodes.
*    Allocates memory for the structures, creates RDMA CM IDs for every node.
*
* Parameters:
*
*    ctx - Application contexts.
*    user_param - User parameters from the parser.
*    hints - RDMA address information.
*    retry - Whether this is a retry attempt.
*
* Return value:
*    rc - On success: SUCCESS(0), on failure: FAILURE(1).
*
*/
int rdma_cm_allocate_nodes(struct pingpong_context *ctx,
	struct perftest_parameters *user_param, struct rdma_addrinfo *hints, bool retry);

/* rdma_cm_destroy_qps:
*
* Description:
*
*    Destroys all RDMA CM QPs.
*
* Parameters:
*
*    ctx - Application contexts.
*    user_param - User parameters from the parser.
*
* Return value:
*    None.
*
*/
void rdma_cm_destroy_qps(struct pingpong_context *ctx,
	struct perftest_parameters *user_param);

/* rdma_cm_destroy_cma:
*
* Description:
*
*    Destroys RDMA CM resources.
*    Destroys RDMA CM IDs for every QP, event channel,
*    RDMA address info and frees RDMA CM nodes memory.
*
* Parameters:
*
*    ctx - Application contexts.
*    user_param - User parameters from the parser.
*
* Return value:
*    None.
*
*/
int rdma_cm_destroy_cma(struct pingpong_context *ctx,
	struct perftest_parameters *user_param);

/* rdma_cm_destroy_master:
*
* Description:
*
*    Cleans up the core global resources for RDMA CM.
*    Frees the event channel, address information, and nodes array.
*
* Parameters:
*
*    ctx - Application contexts.
*
* Return value:
*    None.
*/
void rdma_cm_destroy_master(struct pingpong_context *ctx);

/* error_handler:
*
* Description:
*
*    Error handler.
*    Prints error message with ERRNO string and returns FAILURE.
*
* Parameters:
*
*    error_message - Error message.
*
* Return value:
*    Failure: FAILURE(1).
*
*/
int error_handler(char *error_message);

void check_bf_support(struct pingpong_context *ctx);

/* Data validation helpers */
int data_validation_init(struct pingpong_context *ctx,
	struct perftest_parameters *user_param);
int data_validation_start(struct pingpong_context *ctx,
	 struct perftest_parameters *user_param,
	 const char *role);
int data_validation_stop_and_report(struct pingpong_context *ctx,
			   struct perftest_parameters *user_param,
			   const char *role);
void data_validation_destroy(struct pingpong_context *ctx);

#endif /* PERFTEST_RESOURCES_H */
