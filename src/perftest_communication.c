#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>
#include <getopt.h>
#if !defined(__FreeBSD__)
#include <malloc.h>
#include <byteswap.h>
#endif
#include <errno.h>
#include <arpa/inet.h>
#include <poll.h>
#include <time.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include "perftest_communication.h"
#include "host_memory.h"
#ifdef HAVE_SRD
#include <infiniband/efadv.h>
#endif
#if defined(__FreeBSD__)
#include <ctype.h>
#endif

#if defined(__FreeBSD__)
#define s6_addr32 __u6_addr.__u6_addr32
/* states: S_N: normal, S_I: comparing integral part, S_F: comparing
           fractional parts, S_Z: idem but with leading Zeroes only */
#define  S_N    0x0
#define  S_I    0x4
#define  S_F    0x8
#define  S_Z    0xC

/* result_type: CMP: return diff; LEN: compare using len_diff/diff */
#define  CMP    2
#define  LEN    3


/* Compare S1 and S2 as strings holding indices/version numbers,
   returning less than, equal to or greater than zero if S1 is less than,
   equal to or greater than S2 (for more info, see the Glibc texinfo doc).  */
// cppcheck-suppress unusedFunction
int strverscmp (const char *s1, const char *s2)
{
  const unsigned char *p1 = (const unsigned char *) s1;
  const unsigned char *p2 = (const unsigned char *) s2;
  unsigned char c1, c2;
  int state;
  int diff;

  /* Symbol(s)    0       [1-9]   others  (padding)
     Transition   (10) 0  (01) d  (00) x  (11) -   */
  static const unsigned int next_state[] =
    {
      /* state    x    d    0    - */
      /* S_N */  S_N, S_I, S_Z, S_N,
      /* S_I */  S_N, S_I, S_I, S_I,
      /* S_F */  S_N, S_F, S_F, S_F,
      /* S_Z */  S_N, S_F, S_Z, S_Z
    };

  static const int result_type[] =
    {
      /* state   x/x  x/d  x/0  x/-  d/x  d/d  d/0  d/-
                 0/x  0/d  0/0  0/-  -/x  -/d  -/0  -/- */

      /* S_N */  CMP, CMP, CMP, CMP, CMP, LEN, CMP, CMP,
                 CMP, CMP, CMP, CMP, CMP, CMP, CMP, CMP,
      /* S_I */  CMP, -1,  -1,  CMP, +1,  LEN, LEN, CMP,
                 +1,  LEN, LEN, CMP, CMP, CMP, CMP, CMP,
      /* S_F */  CMP, CMP, CMP, CMP, CMP, LEN, CMP, CMP,
                 CMP, CMP, CMP, CMP, CMP, CMP, CMP, CMP,
      /* S_Z */  CMP, +1,  +1,  CMP, -1,  CMP, CMP, CMP,
                 -1,  CMP, CMP, CMP
    };

  if (p1 == p2)
    return 0;

  c1 = *p1++;
  c2 = *p2++;
  /* Hint: '0' is a digit too.  */
  state = S_N | ((c1 == '0') + (isdigit (c1) != 0));

  while ((diff = c1 - c2) == 0 && c1 != '\0')
    {
      state = next_state[state];
      c1 = *p1++;
      c2 = *p2++;
      state |= (c1 == '0') + (isdigit (c1) != 0);
    }

  state = result_type[state << 2 | (((c2 == '0') + (isdigit (c2) != 0)))];

  switch (state)
    {
    case CMP:
      return diff;

    case LEN:
      while (isdigit (*p1++))
	if (!isdigit (*p2++))
	  return 1;

      return isdigit (*p2) ? -1 : diff;

    default:
      return state;
    }
}
#endif
/******************************************************************************
 *
 ******************************************************************************/

static const char *sideArray[]  = {"local", "remote"};
static const char *gidArray[]   = {"GID"  , "MGID"};

static int comm_deadline_init(struct comm_deadline *deadline,
		unsigned int timeout_seconds);
static int comm_timespec_remaining_ms(const struct timespec *expires);
static int comm_deadline_remaining_ms(const struct comm_deadline *deadline);
static int comm_deadline_next_ms(struct comm_deadline *deadline);
static int comm_deadline_warning_due(struct comm_deadline *deadline);
static int comm_poll_cq(struct ibv_cq *cq,
		struct ibv_wc *wc,
		struct comm_deadline *deadline, const char *operation);
static int comm_poll_cq_terminal(struct ibv_cq *cq, struct ibv_wc *wc);
static int comm_socket_write(int fd, const void *buffer, size_t size,
		struct comm_deadline *deadline);
static int comm_socket_read(int fd, void *buffer, size_t size,
		struct comm_deadline *deadline);
static int comm_socket_read_terminal(int fd, void *buffer, size_t size);

static inline int valid_mtu_size(int mtu_size)
{
	return !(mtu_size < IBV_MTU_256 || mtu_size > IBV_MTU_4096);
}

static inline int ipv6_addr_v4mapped(const struct in6_addr *a)
{
	return ((a->s6_addr32[0] | a->s6_addr32[1]) |
			(a->s6_addr32[2] ^ htonl(0x0000ffff))) == 0UL ||
			/* IPv4 encoded multicast addresses */
			(a->s6_addr32[0] == htonl(0xff0e0000) &&
			((a->s6_addr32[1] |
			(a->s6_addr32[2] ^ htonl(0x0000ffff))) == 0UL));
}

/* Detect link-local scope in a GID address.
 * IPv6: fe80::/10 per RFC 4291.
 * IPv4-mapped: ::ffff:169.254.x.x per RFC 3927. */
static inline int is_gid_link_local(const struct in6_addr *a, int is_ipv4)
{
	if (is_ipv4)
		return (a->s6_addr[12] == 0xa9) && (a->s6_addr[13] == 0xfe);
	return (a->s6_addr[0] == 0xfe) && ((a->s6_addr[1] & 0xc0) == 0x80);
}


/******************************************************************************
 *
 ******************************************************************************/
// cppcheck-suppress unusedFunction
double bswap_double(double x)
{
	union {
		double ddata;
		uint64_t u64data;
	} d1, d2;

	d1.ddata = x;
	d2.u64data = bswap_64(d1.u64data);
	return d2.ddata;
}

/******************************************************************************
 *
 ******************************************************************************/


static int post_one_recv_wqe(struct pingpong_context *ctx)
{
	struct ibv_recv_wr wr;
	struct ibv_recv_wr *bad_wr;
	struct ibv_sge list;

	list.addr   = buf_to_mr_addr(ctx, 0, ctx->buf[0]);
	list.length = MAX(sizeof(struct pingpong_dest), KV_BUF_SIZE);
	list.lkey   = ctx->mr[0]->lkey;

	wr.next = NULL;
	wr.wr_id = SYNC_SPEC_ID;
	wr.sg_list = &list;
	wr.num_sge = 1;

	if (ibv_post_recv(ctx->qp[0],&wr,&bad_wr)) {
		fprintf(stderr, "Function ibv_post_recv failed for RDMA_CM QP\n");
		return FAILURE;
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
static int post_recv_to_get_ah(struct pingpong_context *ctx)
{
	struct ibv_recv_wr wr;
	struct ibv_recv_wr *bad_wr;
	struct ibv_sge list;

	list.addr   = buf_to_mr_addr(ctx, 0, ctx->buf[0]);
	list.length = UD_ADDITION + sizeof(uint32_t);
	list.lkey   = ctx->mr[0]->lkey;

	wr.next = NULL;
	wr.wr_id = 0;
	wr.sg_list = &list;
	wr.num_sge = 1;

	if (ibv_post_recv(ctx->qp[0],&wr,&bad_wr)) {
		fprintf(stderr, "Function ibv_post_recv failed for RDMA_CM QP\n");
		return FAILURE;
	}

	return SUCCESS;

}

/******************************************************************************
 *
 ******************************************************************************/
static int send_qp_num_for_ah(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	struct ibv_send_wr wr;
	struct ibv_send_wr *bad_wr;
	struct ibv_sge list;
	struct ibv_wc wc;
	int ne;

	memcpy(ctx->buf[0], &ctx->qp[0]->qp_num, sizeof(uint32_t));

	list.addr   = buf_to_mr_addr(ctx, 0, ctx->buf[0]);
	list.length = sizeof(uint32_t);
	list.lkey   = ctx->mr[0]->lkey;

	wr.wr_id      = 0;
	wr.sg_list    = &list;
	wr.num_sge    = 1;
	wr.opcode     = IBV_WR_SEND_WITH_IMM;
	wr.send_flags = IBV_SEND_SIGNALED;
	wr.next       = NULL;
	wr.imm_data   = htonl(ctx->qp[0]->qp_num);

	wr.wr.ud.ah = ctx->ah[0];
	wr.wr.ud.remote_qpn  = user_param->rem_ud_qpn;
	wr.wr.ud.remote_qkey = user_param->rem_ud_qkey;


	if (ibv_post_send(ctx->qp[0],&wr,&bad_wr)) {
		fprintf(stderr, "Function ibv_post_send failed\n");
		return 1;
	}

	do {
		ne = ibv_poll_cq(ctx->send_cq, 1,&wc);
	} while (ne == 0);

	//coverity[uninit_use]
	if (wc.status || wc.opcode != IBV_WC_SEND || wc.wr_id != 0) {
		fprintf(stderr, " Couldn't post send my QP number %d\n",(int)wc.status);
		return 1;
	}

	return 0;

}

/******************************************************************************
 *
 ******************************************************************************/
static int create_ah_from_wc_recv(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	struct ibv_qp_attr attr;
	struct ibv_qp_init_attr init_attr;
	struct ibv_wc wc;
	int ne;

	do {
		ne = ibv_poll_cq(ctx->recv_cq,1,&wc);
	} while (ne == 0);

	//coverity[uninit_use]
	if (wc.status || !(wc.opcode & IBV_WC_RECV) || wc.wr_id != 0) {
		fprintf(stderr, "Bad wc status when trying to create AH -- %d -- %d \n",(int)wc.status,(int)wc.wr_id);
		return 1;
	}

	ctx->ah[0] = ibv_create_ah_from_wc(ctx->pd, &wc, (struct ibv_grh*)ctx->buf[0], ctx->cm_id->port_num);
	user_param->ah_allocated = 1;
	user_param->rem_ud_qpn = ntohl(wc.imm_data);
	ibv_query_qp(ctx->qp[0],&attr, IBV_QP_QKEY,&init_attr);
	//coverity[uninit_use]
	user_param->rem_ud_qkey = attr.qkey;

	return 0;
}


/******************************************************************************
 *
 ******************************************************************************/
static int ethernet_write_keys(struct pingpong_dest *my_dest,
		struct perftest_comm *comm,
		struct comm_deadline *deadline)
{
	int dv = comm->rdma_params->data_validation;

	if (my_dest->gid_index == -1) {
		int msg_size = dv ? KEY_MSG_SIZE_DV : KEY_MSG_SIZE;
		char msg[msg_size];
		if (dv)
			sprintf(msg, KEY_PRINT_FMT_DV, my_dest->lid, my_dest->out_reads,
				my_dest->qpn, my_dest->psn, my_dest->rkey, my_dest->vaddr,
				my_dest->tail_markers_vaddr, my_dest->srqn);
		else
			sprintf(msg, KEY_PRINT_FMT, my_dest->lid, my_dest->out_reads,
					my_dest->qpn, my_dest->psn, my_dest->rkey, my_dest->vaddr,
					my_dest->srqn);

		if (comm_socket_write(comm->rdma_params->sockfd, msg,
				sizeof(msg), deadline)) {
			fprintf(stderr, "Couldn't send local address\n");
			return 1;
		}

	} else {
		int msg_size = dv ? KEY_MSG_SIZE_GID_DV : KEY_MSG_SIZE_GID;
		char msg[msg_size];

		if (dv) {
			sprintf(msg, KEY_PRINT_FMT_GID_DV, my_dest->lid, my_dest->out_reads,
				my_dest->qpn, my_dest->psn, my_dest->rkey, my_dest->vaddr,
				my_dest->tail_markers_vaddr,
				my_dest->gid.raw[0], my_dest->gid.raw[1],
				my_dest->gid.raw[2], my_dest->gid.raw[3],
				my_dest->gid.raw[4], my_dest->gid.raw[5],
				my_dest->gid.raw[6], my_dest->gid.raw[7],
				my_dest->gid.raw[8], my_dest->gid.raw[9],
				my_dest->gid.raw[10], my_dest->gid.raw[11],
				my_dest->gid.raw[12], my_dest->gid.raw[13],
				my_dest->gid.raw[14], my_dest->gid.raw[15],
				my_dest->srqn);
		} else {
			sprintf(msg, KEY_PRINT_FMT_GID, my_dest->lid, my_dest->out_reads,
					my_dest->qpn, my_dest->psn, my_dest->rkey, my_dest->vaddr,
					my_dest->gid.raw[0], my_dest->gid.raw[1],
					my_dest->gid.raw[2], my_dest->gid.raw[3],
					my_dest->gid.raw[4], my_dest->gid.raw[5],
					my_dest->gid.raw[6], my_dest->gid.raw[7],
					my_dest->gid.raw[8], my_dest->gid.raw[9],
					my_dest->gid.raw[10], my_dest->gid.raw[11],
					my_dest->gid.raw[12], my_dest->gid.raw[13],
					my_dest->gid.raw[14], my_dest->gid.raw[15],
					my_dest->srqn);
		}

		if (comm_socket_write(comm->rdma_params->sockfd, msg,
				sizeof(msg), deadline)) {
			fprintf(stderr, "Couldn't send local address\n");
			return 1;
		}

	}

	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
static int ethernet_read_keys(struct pingpong_dest *rem_dest,
		struct perftest_comm *comm, enum comm_handshake_role role,
		struct comm_deadline *deadline)
{
	int dv = comm->rdma_params->data_validation;

	if (rem_dest->gid_index == -1) {

		int parsed;
		int msg_size = dv ? KEY_MSG_SIZE_DV : KEY_MSG_SIZE;
		char msg[msg_size];

		if ((role == COMM_HANDSHAKE_TERMINAL &&
		     comm_socket_read_terminal(comm->rdma_params->sockfd, msg,
			     msg_size)) ||
		    (role == COMM_HANDSHAKE_SETUP &&
		     comm_socket_read(comm->rdma_params->sockfd, msg,
			     msg_size, deadline))) {
			fprintf(stderr, "ethernet_read_keys: Couldn't read remote address\n");
			return 1;
		}

		if (dv) {
			parsed = sscanf(msg,KEY_PRINT_FMT_DV,(unsigned int*)&rem_dest->lid,
				(unsigned int*)&rem_dest->out_reads,(unsigned int*)&rem_dest->qpn,
				(unsigned int*)&rem_dest->psn, &rem_dest->rkey,&rem_dest->vaddr,
				&rem_dest->tail_markers_vaddr,&rem_dest->srqn);

		if (parsed != 8) {
			//coverity[string_null]
			fprintf(stderr, "Couldn't parse line <%.*s>\n",(int)sizeof msg, msg);
			return 1;
		}
		} else {
			parsed = sscanf(msg, KEY_PRINT_FMT,
					(unsigned int*)&rem_dest->lid,
					(unsigned int*)&rem_dest->out_reads,
					(unsigned int*)&rem_dest->qpn,
					(unsigned int*)&rem_dest->psn,
					&rem_dest->rkey, &rem_dest->vaddr,
					&rem_dest->srqn);
			if (parsed != 7) {
				fprintf(stderr, "Couldn't parse line <%.*s>\n", msg_size, msg);
				return 1;
			}
		}

	} else {

		char msg[KEY_MSG_SIZE_GID_DV];
		int msg_size = dv ? KEY_MSG_SIZE_GID_DV : KEY_MSG_SIZE_GID;
		char *pstr = msg, *term;
		char tmp[120];
		int i;

		if ((role == COMM_HANDSHAKE_TERMINAL &&
		     comm_socket_read_terminal(comm->rdma_params->sockfd, msg,
			     msg_size)) ||
		    (role == COMM_HANDSHAKE_SETUP &&
		     comm_socket_read(comm->rdma_params->sockfd, msg,
			     msg_size, deadline))) {
			fprintf(stderr, "ethernet_read_keys: Couldn't read remote address\n");
			return 1;
		}

		term = strpbrk(pstr, ":");
		memcpy(tmp, pstr, term - pstr);
		tmp[term - pstr] = 0;
		rem_dest->lid = (int)strtol(tmp, NULL, 16); /*LID*/

		pstr += term - pstr + 1;
		term = strpbrk(pstr, ":");
		memcpy(tmp, pstr, term - pstr);
		tmp[term - pstr] = 0;
		rem_dest->out_reads = (int)strtol(tmp, NULL, 16); /*OUT_READS*/

		pstr += term - pstr + 1;
		term = strpbrk(pstr, ":");
		memcpy(tmp, pstr, term - pstr);
		tmp[term - pstr] = 0;
		rem_dest->qpn = (int)strtol(tmp, NULL, 16); /*QPN*/

		pstr += term - pstr + 1;
		term = strpbrk(pstr, ":");
		memcpy(tmp, pstr, term - pstr);
		tmp[term - pstr] = 0;
		rem_dest->psn = (int)strtol(tmp, NULL, 16); /*PSN*/

		pstr += term - pstr + 1;
		term = strpbrk(pstr, ":");
		memcpy(tmp, pstr, term - pstr);
		tmp[term - pstr] = 0;
		rem_dest->rkey = (unsigned)strtoul(tmp, NULL, 16); /*RKEY*/

		pstr += term - pstr + 1;
		term = strpbrk(pstr, ":");
		memcpy(tmp, pstr, term - pstr);
		tmp[term - pstr] = 0;
		rem_dest->vaddr = strtoull(tmp, NULL, 16); /*VA*/

		if (dv) {
			pstr += term - pstr + 1;
			term = strpbrk(pstr, ":");
			memcpy(tmp, pstr, term - pstr);
			tmp[term - pstr] = 0;

			rem_dest->tail_markers_vaddr = strtoull(tmp, NULL, 16); /*TAIL_MARKERS_VA*/
		}

		for (i = 0; i < 15; ++i) {
			pstr += term - pstr + 1;
			term = strpbrk(pstr, ":");
			memcpy(tmp, pstr, term - pstr);
			tmp[term - pstr] = 0;
			rem_dest->gid.raw[i] = (unsigned char)strtoll(tmp, NULL, 16);
		}

		pstr += term - pstr + 1;
		strcpy(tmp, pstr);
		rem_dest->gid.raw[15] = (unsigned char)strtoll(tmp, NULL, 16);

		pstr += term - pstr + 4;
		term = strpbrk(pstr, ":");
		memcpy(tmp, pstr, term - pstr);
		tmp[term - pstr] = 0;
		rem_dest->srqn = (unsigned)strtoul(tmp, NULL, 16); /*SRQN*/

	}
	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
static int rdma_write_keys(struct pingpong_dest *my_dest,
		struct perftest_comm *comm,
		struct comm_deadline *deadline)
{
	struct ibv_send_wr wr;
	struct ibv_send_wr *bad_wr;
	struct ibv_sge list;
	struct ibv_wc wc;

	#ifdef HAVE_ENDIAN
	int i;
	struct pingpong_dest m_my_dest;

	m_my_dest.lid 		= htobe32(my_dest->lid);
	m_my_dest.out_reads 	= htobe32(my_dest->out_reads);
	m_my_dest.qpn 		= htobe32(my_dest->qpn);
	m_my_dest.psn 		= htobe32(my_dest->psn);
	m_my_dest.rkey 		= htobe32(my_dest->rkey);
	m_my_dest.srqn		= htobe32(my_dest->srqn);
	m_my_dest.gid_index	= htobe32(my_dest->gid_index);
	m_my_dest.vaddr		= htobe64(my_dest->vaddr);
	m_my_dest.tail_markers_vaddr = htobe64(my_dest->tail_markers_vaddr);

	for(i=0; i<16; i++) {
		m_my_dest.gid.raw[i] = my_dest->gid.raw[i];
	}

	memcpy(comm->rdma_ctx->buf[0], &m_my_dest, sizeof(m_my_dest));
	#else
	memcpy(comm->rdma_ctx->buf[0], my_dest, sizeof(*my_dest));
	#endif
	list.addr   = (uintptr_t)comm->rdma_ctx->buf[0];
	list.length = sizeof(struct pingpong_dest);
	list.lkey   = comm->rdma_ctx->mr[0]->lkey;


	wr.wr_id      = SYNC_SPEC_ID;
	wr.sg_list    = &list;
	wr.num_sge    = 1;
	wr.opcode     = IBV_WR_SEND;
	wr.send_flags = IBV_SEND_SIGNALED;
	wr.next       = NULL;

	if (ibv_post_send(comm->rdma_ctx->qp[0],&wr,&bad_wr)) {
		fprintf(stderr, "Function ibv_post_send failed\n");
		return 1;
	}

	if (comm_poll_cq(comm->rdma_ctx->send_cq, &wc,
			 deadline, "SEND"))
		return 1;

	//coverity[uninit_use]
	if (wc.status || wc.opcode != IBV_WC_SEND || wc.wr_id != SYNC_SPEC_ID) {
		fprintf(stderr, " Bad wc status %d\n",(int)wc.status);
		return 1;
	}

	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
static int rdma_read_keys(struct pingpong_dest *rem_dest,
		struct perftest_comm *comm, enum comm_handshake_role role,
		struct comm_deadline *deadline)
{
	#ifdef HAVE_ENDIAN
	struct pingpong_dest a_rem_dest;
	#endif
	struct ibv_wc wc;

	if (role == COMM_HANDSHAKE_TERMINAL) {
		if (comm_poll_cq_terminal(comm->rdma_ctx->recv_cq, &wc))
			return 1;
	} else if (comm_poll_cq(comm->rdma_ctx->recv_cq, &wc, deadline,
			"RECV")) {
		return 1;
	}

	if (wc.status || !(wc.opcode & IBV_WC_RECV) || wc.wr_id != SYNC_SPEC_ID) {
		//coverity[uninit_use_in_call]
		fprintf(stderr, "Bad wc status -- %d -- %d\n", (int)wc.status, (int)wc.wr_id);
		return 1;
	}

	#ifdef HAVE_ENDIAN
	memcpy(&a_rem_dest, comm->rdma_ctx->buf[0], sizeof(a_rem_dest));
	rem_dest->lid   = ntohl(a_rem_dest.lid);
	rem_dest->out_reads     = ntohl(a_rem_dest.out_reads);
	rem_dest->qpn   = ntohl(a_rem_dest.qpn);
	rem_dest->psn   = ntohl(a_rem_dest.psn);
	rem_dest->rkey  = ntohl(a_rem_dest.rkey);
	rem_dest->vaddr         = be64toh(a_rem_dest.vaddr);
	rem_dest->tail_markers_vaddr = be64toh(a_rem_dest.tail_markers_vaddr);
	memcpy(rem_dest->gid.raw, &(a_rem_dest.gid), 16*sizeof(uint8_t));
	rem_dest->srqn  = ntohl(a_rem_dest.srqn);
	rem_dest->gid_index = ntohl(a_rem_dest.gid_index);
	#else
	memcpy(rem_dest, comm->rdma_ctx->buf[0], sizeof(*rem_dest));
	#endif

	if (post_one_recv_wqe(comm->rdma_ctx)) {
		fprintf(stderr, "Couldn't post send \n");
		return 1;
	}

	return 0;
}

#ifdef HAVE_GID_TYPE
#ifndef HAVE_GID_TYPE_DECLARED
enum ibv_gid_type
{
	IBV_GID_TYPE_IB_ROCE_V1,
	IBV_GID_TYPE_ROCE_V2,
};

int ibv_query_gid_type(struct ibv_context *context, uint8_t port_num,
	unsigned int index, enum ibv_gid_type *type);

#endif

struct roce_version_sorted_enum {
	enum ibv_gid_type type;
	int rate;
};

/* This struct defines which RoCE version is more important for default usage */
#ifndef HAVE_GID_TYPE_DECLARED
struct roce_version_sorted_enum roce_versions_sorted[] = {
	{IBV_GID_TYPE_IB_ROCE_V1, 1},
	{IBV_GID_TYPE_ROCE_V2, 2},
};
#else
struct roce_version_sorted_enum roce_versions_sorted[] = {
	{IBV_GID_TYPE_ROCE_V1, 1},
	{IBV_GID_TYPE_ROCE_V2, 2},
};
#endif

int find_roce_version_rate(enum ibv_gid_type roce_ver) {
	int i;
	int arr_len = GET_ARRAY_SIZE(roce_versions_sorted);

	for (i = 0; i < arr_len; i++)
	{
		if (roce_versions_sorted[i].type == roce_ver)
			return roce_versions_sorted[i].rate;
	}
	return -1;
}
#endif

/* Weights for GID scoring — each weight must exceed the maximum
 * contribution of all lower-priority criteria combined. */
enum gid_score_weights {
	GID_SCORE_ROCE_MAX	= 9,
	GID_SCORE_GLOBAL_SCOPE	= 10,
	GID_SCORE_ADDR_FAMILY	= 100,
};

/*
 * Score a single GID table entry for automatic GID index selection.
 *
 * Scoring priorities (highest weight first):
 *   +GID_SCORE_ADDR_FAMILY   address family matches user preference (--ipv6 / default IPv4)
 *   +GID_SCORE_GLOBAL_SCOPE  address has global/ULA scope, not link-local
 *                            (fe80::/10 for IPv6, 169.254.0.0/16 for IPv4-mapped)
 *   +N                       RoCE version rate (v2=2 > v1=1), clamped to GID_SCORE_ROCE_MAX
 *
 * Returns -1 for entries that should be skipped (query failure or empty GID).
 */
static int compute_gid_score(struct ibv_context *context, uint8_t port,
			     int index, int prefer_ipv6)
{
	union ibv_gid gid;
	static const union ibv_gid zero_gid;
	int score = 0;
	int is_ipv4;

	if (ibv_query_gid(context, port, index, &gid))
		return -1;

	if (!memcmp(&gid, &zero_gid, sizeof(gid)))
		return -1;

	is_ipv4 = ipv6_addr_v4mapped((struct in6_addr *)gid.raw);

	if ((prefer_ipv6 && !is_ipv4) || (!prefer_ipv6 && is_ipv4))
		score += GID_SCORE_ADDR_FAMILY;

	if (!is_gid_link_local((struct in6_addr *)gid.raw, is_ipv4))
		score += GID_SCORE_GLOBAL_SCOPE;

#ifdef HAVE_GID_TYPE
	{
		int roce_rate = 0;
#ifdef HAVE_GID_TYPE_DECLARED
		struct ibv_gid_entry gid_entry;
		if (!ibv_query_gid_ex(context, port, index, &gid_entry, 0))
			roce_rate = find_roce_version_rate(gid_entry.gid_type);
#else
		enum ibv_gid_type gid_type;
		if (!ibv_query_gid_type(context, port, index, &gid_type))
			roce_rate = find_roce_version_rate(gid_type);
#endif
		if (roce_rate > 0)
			score += roce_rate < GID_SCORE_ROCE_MAX ? roce_rate : GID_SCORE_ROCE_MAX;
	}
#endif

	return score;
}

static int get_best_gid_index(struct pingpong_context *ctx,
			      struct perftest_parameters *user_param,
			      struct ibv_port_attr *attr, uint8_t port)
{
	int best_index = -1;
	int best_score = -1;
	int i;

	/* The GID table length is device/port dependent. */
	for (i = 0; i < attr->gid_tbl_len; i++) {
		int score = compute_gid_score(ctx->context, port,
					      i, user_param->ipv6);
		if (score > best_score) {
			best_score = score;
			best_index = i;
		}
	}

	return best_index;
}

int validate_gid_index(struct pingpong_context *ctx,
		uint8_t port_num, int gid_index, int gid_tbl_len)
{
	const char *dev_name = "unknown";

	if (ctx && ctx->context && ctx->context->device)
		dev_name = ibv_get_device_name(ctx->context->device);

	if (gid_index < 0 || gid_tbl_len <= 0 || gid_index >= gid_tbl_len) {
		fprintf(stderr, "GID index out of range for device %s port %u: requested gid index %d, detected gid_tbl_len %d\n",
			dev_name, (unsigned)port_num, gid_index, gid_tbl_len);
		return FAILURE;
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
static int set_source_address(struct perftest_comm *comm, struct sockaddr *source, socklen_t *addrlen) {
    if (comm->rdma_params->ai_family == AF_INET) {
        struct sockaddr_in *source_ipv4 = (struct sockaddr_in *)source;
        memset(source_ipv4, 0, sizeof(*source_ipv4));
        source_ipv4->sin_family = AF_INET;
        source_ipv4->sin_addr.s_addr = inet_addr(comm->rdma_params->source_ip);

		if (source_ipv4->sin_addr.s_addr < 0) {
			fprintf(stderr, "Invalid source address.\n");
			return 1;
		}

        *addrlen = sizeof(*source_ipv4);
        return 0;

    } else if (comm->rdma_params->ai_family == AF_INET6) {
        struct sockaddr_in6 *source_ipv6 = (struct sockaddr_in6 *)source;
        memset(source_ipv6, 0, sizeof(*source_ipv6));
        source_ipv6->sin6_family = AF_INET6;

        if (inet_pton(AF_INET6, comm->rdma_params->source_ip, &source_ipv6->sin6_addr) != 1) {
            fprintf(stderr, "Invalid IPv6 source address.\n");
            return 1;
        }

        *addrlen = sizeof(*source_ipv6);
        return 0;
    }

    fprintf(stderr, "Unsupported address family for source IP.\n");
    return 1;
}

/******************************************************************************
 *
 ******************************************************************************/
static int ethernet_client_connect(struct perftest_comm *comm) {
    struct addrinfo *res, *t;
    struct addrinfo hints;
    char *service;
    struct sockaddr *source = NULL;
    socklen_t addrlen = 0;
    int sockfd = -1;

    memset(&hints, 0, sizeof hints);
    hints.ai_family   = comm->rdma_params->ai_family;
    hints.ai_socktype = SOCK_STREAM;

    if (comm->rdma_params->has_source_ip) {
        source = malloc(sizeof(struct sockaddr_storage));

        if (!source) {
            fprintf(stderr, "Failed to allocate memory for source address.\n");
            return 1;
        }

		memset(source, 0, sizeof(struct sockaddr_storage));

        if (set_source_address(comm, source, &addrlen)) {
            free(source);
            fprintf(stderr, "Failed to set source address.\n");
            return 1;
        }
    }

    if (check_add_port(&service, comm->rdma_params->port, comm->rdma_params->servername, &hints, &res)) {
        fprintf(stderr, "Problem in resolving basic address and port\n");
        if (source) free(source);
        return 1;
    }

    for (t = res; t; t = t->ai_next) {
        sockfd = socket(t->ai_family, t->ai_socktype, t->ai_protocol);
        if (sockfd >= 0) {
            if (comm->rdma_params->has_source_ip) {
                if (bind(sockfd, source, addrlen) < 0) {
                    fprintf(stderr, "Failed to bind socket\n");
                    close(sockfd);
                    sockfd = -1;
                    break;
                }
            }
            if (!connect(sockfd, t->ai_addr, t->ai_addrlen))
                break;
            close(sockfd);
            sockfd = -1;
        }
    }

    freeaddrinfo(res);

    if (source) free(source);

    if (sockfd < 0) {
        fprintf(stderr, "Couldn't connect to %s:%d\n", comm->rdma_params->servername, comm->rdma_params->port);
        return 1;
    }

    comm->rdma_params->sockfd = sockfd;
    return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
static int ethernet_server_connect(struct perftest_comm *comm)
{
	struct addrinfo *res, *t;
	struct addrinfo hints;
	char *service;
	int n;
	int sockfd = -1, connfd;
	char *src_ip = comm->rdma_params->has_source_ip ? comm->rdma_params->source_ip : NULL;

	memset(&hints, 0, sizeof hints);
	hints.ai_flags    = AI_PASSIVE;
	hints.ai_family   = comm->rdma_params->ai_family;
	hints.ai_socktype = SOCK_STREAM;

	if (check_add_port(&service,comm->rdma_params->port,src_ip,&hints,&res))
	{
		fprintf(stderr, "Problem in resolving basic address and port\n");
		return 1;
	}

	for (t = res; t; t = t->ai_next) {
		if (t->ai_family != comm->rdma_params->ai_family)
			continue;

		sockfd = socket(t->ai_family, t->ai_socktype, t->ai_protocol);

		if (sockfd >= 0) {
			n = 1;
			setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &n, sizeof n);
			if (!bind(sockfd, t->ai_addr, t->ai_addrlen))
				break;
			close(sockfd);
			sockfd = -1;
		}
	}
	freeaddrinfo(res);

	if (sockfd < 0) {
		fprintf(stderr, "Couldn't listen to port %d\n", comm->rdma_params->port);
		return 1;
	}

	listen(sockfd, 1);
	connfd = accept(sockfd, NULL, 0);

	if (connfd < 0) {
		perror("server accept");
		fprintf(stderr, "accept() failed\n");
		close(sockfd);
		return 1;
	}
	close(sockfd);
	comm->rdma_params->sockfd = connfd;
	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
int set_up_connection(struct pingpong_context *ctx,
		struct perftest_parameters *user_param,
		struct pingpong_dest *my_dest)
{
	int num_of_qps = user_param->num_of_qps;
	int num_of_qps_per_port = user_param->num_of_qps / 2;
	int i;
	union ibv_gid temp_gid;
	union ibv_gid temp_gid2;
	struct ibv_port_attr attr;

	srand48(getpid() * time(NULL));

	/*in xrc with bidirectional,
	there are send qps and recv qps. the actual number of send/recv qps
	is num_of_qps / 2.
	*/
	if ( (user_param->connection_type == DC || user_param->use_xrc) && (user_param->duplex || user_param->tst == LAT)) {
		num_of_qps /= 2;
		num_of_qps_per_port = num_of_qps / 2;
	}

	if (user_param->gid_index != DEF_GID_INDEX || user_param->use_gid_user) {
		if (ibv_query_port(ctx->context, user_param->ib_port, &attr))
			return 0;

		if (user_param->use_gid_user) {
			if (validate_gid_index(ctx, user_param->ib_port,
					       user_param->gid_index, attr.gid_tbl_len))
				return -1;
			if (ibv_query_gid(ctx->context, user_param->ib_port, user_param->gid_index, &temp_gid))
				return -1;
		} else {
			//coverity[uninit_use_in_call]
			user_param->gid_index = get_best_gid_index(ctx, user_param, &attr, user_param->ib_port);
			if (user_param->gid_index < 0)
				return -1;
			if (ibv_query_gid(ctx->context, user_param->ib_port, user_param->gid_index, &temp_gid))
				return -1;
		}
	}

	if (user_param->dualport == ON) {
		if (user_param->gid_index2 != -1) {
			if (ibv_query_port(ctx->context, user_param->ib_port2, &attr))
				return 0;

			if (user_param->use_gid_user) {
				if (validate_gid_index(ctx, user_param->ib_port2,
						       user_param->gid_index2, attr.gid_tbl_len))
					return -1;
				if (ibv_query_gid(ctx->context, user_param->ib_port2, user_param->gid_index2, &temp_gid2))
					return -1;
			} else {
				user_param->gid_index2 = get_best_gid_index(ctx, user_param, &attr, user_param->ib_port2);
				if (user_param->gid_index2 < 0)
					return -1;
				if (ibv_query_gid(ctx->context, user_param->ib_port2, user_param->gid_index2, &temp_gid2))
						return -1;
			}
		}
	}

	for (i = 0; i < user_param->num_of_qps; i++) {

		if (user_param->dualport == ON) {
			/*first half of qps are for ib_port and second half are for ib_port2
			in xrc with bidirectional, the first half of qps are xrc_send qps and
			the second half are xrc_recv qps. the first half of the send/recv qps
			are for ib_port1 and the second half are for ib_port2
			*/
			if (i % num_of_qps < num_of_qps_per_port) {
				my_dest[i].lid   = ctx_get_local_lid(ctx->context,user_param->ib_port);
				my_dest[i].gid_index = user_param->gid_index;
			} else {
				my_dest[i].lid   = ctx_get_local_lid(ctx->context,user_param->ib_port2);
				my_dest[i].gid_index = user_param->gid_index2;
			}
		} else {
			/*single-port case*/
			my_dest[i].lid   = ctx_get_local_lid(ctx->context,user_param->ib_port);
			my_dest[i].gid_index = user_param->gid_index;
		}

		my_dest[i].qpn   = ctx->qp[i]->qp_num;
		my_dest[i].psn   = lrand48() & 0xffffff;
		my_dest[i].rkey = user_param->use_null_mr ? ctx->null_mr->lkey : ctx->mr[i]->rkey;

		/* Each qp gives his receive buffer address.*/
		my_dest[i].out_reads = user_param->out_reads;
		my_dest[i].tail_markers_vaddr = 0;  /* Default: not used */
		if (user_param->mr_per_qp)
			my_dest[i].vaddr = buf_to_mr_addr(ctx, i, ctx->buf[i]) + BUFF_SIZE(ctx->size,ctx->cycle_buffer);
		else if (validation_is_async(user_param->data_validation)) {
			if (user_param->verb == READ) {
			/* READ: Publish Pattern Buffers address (offset 0).
				* Peer will RDMA READ from here. */
				my_dest[i].vaddr = buf_to_mr_addr(ctx, 0, ctx->buf[0]);
			} else {
				/* WRITE: Publish recv_slots address (64-byte aligned).
					* Peer will RDMA WRITE to here. */
				my_dest[i].vaddr = buf_to_mr_addr(ctx, 0, ctx->buf[0]) + ctx->recv_slots_offset + i * (user_param->validation_chunks_per_qp*user_param->validation_chunk_size*ctx->payload_size);
			}
			/* Publish tail_markers address (64-byte aligned) for both READ and WRITE */
			my_dest[i].tail_markers_vaddr = buf_to_mr_addr(ctx, 0, ctx->buf[0]) + ctx->tail_markers_offset;
		} else
			my_dest[i].vaddr = buf_to_mr_addr(ctx, 0, ctx->buf[0]) + (user_param->num_of_qps + i)*BUFF_SIZE(ctx->size,ctx->cycle_buffer);

		if (validation_is_sync(user_param->data_validation) && user_param->machine == CLIENT) {
			my_dest[i].tail_markers_vaddr = ctx->data_validation_hint;
		}

		if (user_param->dualport==ON) {

			if (i % num_of_qps < num_of_qps_per_port)
				memcpy(my_dest[i].gid.raw,temp_gid.raw ,16);

			else {
				//coverity[uninit_use_in_call]
				memcpy(my_dest[i].gid.raw,temp_gid2.raw ,16);
			}
		} else {
			//coverity[uninit_use_in_call]
			memcpy(my_dest[i].gid.raw,temp_gid.raw ,16);
		}
	}

	#ifdef HAVE_XRCD
	if (user_param->use_xrc) {
		for (i=0; i < user_param->num_of_qps; i++) {
			if (ibv_get_srq_num(ctx->srq,&(my_dest[i].srqn))) {
				fprintf(stderr, "Couldn't get SRQ number\n");
				return 1;
			}
		}
	}
	#endif

	if(user_param->machine == SERVER || user_param->duplex || user_param->tst == LAT) {
		if (user_param->connection_type == DC) {
			for (i=0; i < user_param->num_of_qps; i++) {
				if (ibv_get_srq_num(ctx->srq, &(my_dest[i].srqn))) {
					fprintf(stderr, "Couldn't get SRQ number\n");
					return 1;
				}
			}
		}
	}
	return 0;
}


/******************************************************************************
 *
 ******************************************************************************/
int rdma_client_connect(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	char *service;
	int temp, num_of_retry = NUM_OF_RETRIES;
	struct sockaddr_storage sin, source_sin;
	struct sockaddr *source_ptr = NULL;
	struct addrinfo *res;
	struct rdma_cm_event *event;
	struct rdma_conn_param conn_param;
	struct addrinfo hints;

	memset(&hints, 0, sizeof hints);
	hints.ai_family   = user_param->ai_family;
	hints.ai_socktype = SOCK_STREAM;

	if (check_add_port(&service,user_param->port,user_param->servername,&hints,&res)) {
		fprintf(stderr, "Problem in resolving basic address and port\n");
		return FAILURE;
	}

	if (res->ai_family != user_param->ai_family) {
		freeaddrinfo(res);
		return FAILURE;
	}

	if (res->ai_addr->sa_family == AF_INET) {
		memcpy(&sin, res->ai_addr, sizeof(struct sockaddr_in));
	}
	else {
		memcpy(&sin, res->ai_addr, sizeof(struct sockaddr_in6));
	}
	sockaddr_set_port((struct sockaddr *)&sin, (unsigned short)user_param->port);
	freeaddrinfo(res);

	if (user_param->has_source_ip) {
		if (check_add_port(&service, 0x0, user_param->source_ip, &hints, &res))
		{
			fprintf(stderr, "Problem in resolving basic address and port\n");
			return FAILURE;
		}
		memset(&source_sin, 0x0, sizeof(source_sin));
		//coverity[deref_after_free]
		if (res->ai_addr->sa_family == AF_INET) {
			memcpy(&source_sin, res->ai_addr, sizeof(struct sockaddr_in));
		}
		else {
			memcpy(&source_sin, res->ai_addr, sizeof(struct sockaddr_in6));
		}
		source_ptr = (struct sockaddr *)&source_sin;
		freeaddrinfo(res);
	}
	while (1)
	{

		if (num_of_retry == 0) {
			fprintf(stderr, "Received %d times ADDR_ERROR\n",NUM_OF_RETRIES);
			return FAILURE;
		}

		if (rdma_resolve_addr(ctx->cm_id, source_ptr, (struct sockaddr *)&sin, 2000)) {
			fprintf(stderr, "rdma_resolve_addr failed\n");
			return FAILURE;
		}

		if (rdma_get_cm_event(ctx->cm_channel,&event)) {
			fprintf(stderr, "rdma_get_cm_events failed\n");
			return FAILURE;
		}

		//coverity[uninit_use]
		if (event->event == RDMA_CM_EVENT_ADDR_ERROR) {
			num_of_retry--;
			rdma_ack_cm_event(event);
			continue;
		}

		if (event->event != RDMA_CM_EVENT_ADDR_RESOLVED) {
			fprintf(stderr, "unexpected CM event %d\n",event->event);
			rdma_ack_cm_event(event);
			return FAILURE;
		}

		rdma_ack_cm_event(event);
		break;
	}

	if (user_param->tos != DEF_TOS) {

		if (rdma_set_option(ctx->cm_id,RDMA_OPTION_ID,RDMA_OPTION_ID_TOS,&user_param->tos,sizeof(uint8_t))) {
			fprintf(stderr, " Set TOS option failed: %d\n",event->event);
			return FAILURE;
		}
	}

	if (rdma_set_option(ctx->cm_id, RDMA_OPTION_ID, RDMA_OPTION_ID_ACK_TIMEOUT,
			    &user_param->qp_timeout, sizeof(uint8_t))) {
		fprintf(stderr, " Set RDMA-CM Ack timeout option failed: %d\n", event->event);
		return FAILURE;
	}

	while (1) {

		if (num_of_retry <= 0) {
			fprintf(stderr, "Received %d times ADDR_ERROR - aborting\n",NUM_OF_RETRIES);
			return FAILURE;
		}

		if (rdma_resolve_route(ctx->cm_id,2000)) {
			fprintf(stderr, "rdma_resolve_route failed\n");
			return FAILURE;
		}

		if (rdma_get_cm_event(ctx->cm_channel,&event)) {
			fprintf(stderr, "rdma_get_cm_events failed\n");
			return FAILURE;
		}

		if (event->event == RDMA_CM_EVENT_ROUTE_ERROR) {
			num_of_retry--;
			rdma_ack_cm_event(event);
			continue;
		}

		if (event->event != RDMA_CM_EVENT_ROUTE_RESOLVED) {
			fprintf(stderr, "unexpected CM event %d\n",event->event);
			rdma_ack_cm_event(event);
			return FAILURE;
		}

		rdma_ack_cm_event(event);
		break;
	}

	ctx->context = ctx->cm_id->verbs;
	temp = user_param->work_rdma_cm;
	user_param->work_rdma_cm = ON;

	if (ctx_init(ctx, user_param)) {
		fprintf(stderr," Unable to create the resources needed by comm struct\n");
		return FAILURE;
	}

	memset(&conn_param, 0, sizeof conn_param);
	if (user_param->verb == READ || user_param->verb == ATOMIC || validation_is_async(user_param->data_validation)) {
		conn_param.responder_resources = user_param->out_reads;
		conn_param.initiator_depth = user_param->out_reads;
	}
	user_param->work_rdma_cm = temp;
	conn_param.retry_count = user_param->retry_count;
	conn_param.rnr_retry_count = 7;

	if (user_param->work_rdma_cm == OFF) {

		if (post_one_recv_wqe(ctx)) {
			fprintf(stderr, "Couldn't post send \n");
			return 1;
		}
	}

	if (rdma_connect(ctx->cm_id,&conn_param)) {
		fprintf(stderr, "Function rdma_connect failed\n");
		return FAILURE;
	}

	if (rdma_get_cm_event(ctx->cm_channel,&event)) {
		fprintf(stderr, "rdma_get_cm_events failed\n");
		return FAILURE;
	}

	if (event->event != RDMA_CM_EVENT_ESTABLISHED) {
		fprintf(stderr, "Unexpected CM event bl blka %s; error: %d.\n",
		rdma_event_str(event->event), event->status);
		rdma_ack_cm_event(event);
		return FAILURE;
	}

	if (user_param->connection_type == UD) {

		user_param->rem_ud_qpn  = event->param.ud.qp_num;
		user_param->rem_ud_qkey = event->param.ud.qkey;

		ctx->ah[0] = ibv_create_ah(ctx->pd,&event->param.ud.ah_attr);
		if (!ctx->ah[0]) {
			printf(" Unable to create address handler for UD QP\n");
			return FAILURE;
		}
		user_param->ah_allocated = 1;

		if (user_param->tst == LAT || (user_param->tst == BW && user_param->duplex)) {

			if (send_qp_num_for_ah(ctx,user_param)) {
				printf(" Unable to send my QP number\n");
				return FAILURE;
			}
		}
	}

	rdma_ack_cm_event(event);
	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
// cppcheck-suppress unusedFunction
int retry_rdma_connect(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int i, max_retries = 10;
	int delay = 100000; /* 100 millisec */

	for (i = 0; i < max_retries; i++) {
		if (create_rdma_resources(ctx,user_param)) {
			fprintf(stderr," Unable to create rdma resources\n");
			return FAILURE;
		}
		if (rdma_client_connect(ctx,user_param) == SUCCESS)
			return SUCCESS;
		if (destroy_rdma_resources(ctx,user_param)) {
			fprintf(stderr,"Unable to destroy rdma resources\n");
			return FAILURE;
		}
		usleep(delay);
	}
	fprintf(stderr,"Unable to connect (retries = %d)\n", max_retries);
	return FAILURE;
}

/******************************************************************************
  + *
  + ******************************************************************************/
int rdma_server_connect(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int temp;
	struct addrinfo *res;
	struct rdma_cm_event *event;
	struct rdma_conn_param conn_param;
	struct addrinfo hints;
	char *service;
	struct sockaddr_storage sin;
	char* src_ip = user_param->has_source_ip ? user_param->source_ip : NULL;

	memset(&hints, 0, sizeof hints);
	hints.ai_flags    = AI_PASSIVE;
	hints.ai_family   = user_param->ai_family;
	hints.ai_socktype = SOCK_STREAM;

	if (check_add_port(&service,user_param->port,src_ip,&hints,&res))
	{
		fprintf(stderr, "Problem in resolving basic address and port\n");
		return FAILURE;
	}

	if (res->ai_family != user_param->ai_family) {
		freeaddrinfo(res);
		return FAILURE;
	}

	if (res->ai_addr->sa_family == AF_INET) {
		memcpy(&sin, res->ai_addr, sizeof(struct sockaddr_in));
	}
	else {
		memcpy(&sin, res->ai_addr, sizeof(struct sockaddr_in6));
	}

	sockaddr_set_port((struct sockaddr *)&sin, (unsigned short)user_param->port);
	freeaddrinfo(res);

	if (rdma_bind_addr(ctx->cm_id_control, (struct sockaddr *)&sin)) {
		fprintf(stderr," rdma_bind_addr failed\n");
		return 1;
	}

	if (rdma_listen(ctx->cm_id_control, user_param->num_of_qps)) {
		fprintf(stderr, "rdma_listen failed\n");
		return 1;
	}

	if (rdma_get_cm_event(ctx->cm_channel,&event)) {
		fprintf(stderr, "rdma_get_cm_events failed\n");
		return 1;
	}

	//coverity[uninit_use]
	if (event->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
		fprintf(stderr, "bad event waiting for connect request %d\n",event->event);
		return 1;
	}

	ctx->cm_id = (struct rdma_cm_id*)event->id;
	if (!ctx->cm_id->verbs) {
		fprintf(stderr, "No verbs device for RDMA CM request on %s; check whether it has a valid GUID\n",
			user_param->ib_devname ? user_param->ib_devname : "the selected device");
		rdma_reject(ctx->cm_id, NULL, 0);
		rdma_ack_cm_event(event);
		return FAILURE;
	}
	ctx->context = ctx->cm_id->verbs;

	if (user_param->work_rdma_cm == ON)
		alloc_ctx(ctx,user_param);

	temp = user_param->work_rdma_cm;
	user_param->work_rdma_cm = ON;

	if (ctx_init(ctx,user_param)) {
		fprintf(stderr," Unable to create the resources needed by comm struct\n");
		return FAILURE;
	}

	memset(&conn_param, 0, sizeof conn_param);
	if (user_param->verb == READ || user_param->verb == ATOMIC || validation_is_async(user_param->data_validation)) {
		conn_param.responder_resources = user_param->out_reads;
		conn_param.initiator_depth = user_param->out_reads;
	}
	if (user_param->connection_type == UD)
		conn_param.qp_num = ctx->qp[0]->qp_num;

	conn_param.retry_count = user_param->retry_count;
	conn_param.rnr_retry_count = 7;
	user_param->work_rdma_cm = temp;

	if (user_param->work_rdma_cm == OFF) {

		if (post_one_recv_wqe(ctx)) {
			fprintf(stderr, "Couldn't post send \n");
			return 1;
		}

	} else if (user_param->connection_type == UD) {

		if (user_param->tst == LAT || (user_param->tst == BW && user_param->duplex)) {

			if (post_recv_to_get_ah(ctx)) {
				fprintf(stderr, "Couldn't post send \n");
				return 1;
			}
		}
	}

	if (rdma_set_option(ctx->cm_id, RDMA_OPTION_ID, RDMA_OPTION_ID_ACK_TIMEOUT,
			    &user_param->qp_timeout, sizeof(uint8_t))) {
		fprintf(stderr, " Set RDMA-CM Ack timeout option failed: %d\n", event->event);
		return FAILURE;
	}

	if (rdma_accept(ctx->cm_id, &conn_param)) {
		fprintf(stderr, "Function rdma_accept failed\n");
		return 1;
	}

	if (user_param->work_rdma_cm && user_param->connection_type == UD) {

		if (user_param->tst == LAT || (user_param->tst == BW && user_param->duplex)) {
			if (create_ah_from_wc_recv(ctx,user_param)) {
				fprintf(stderr, "Unable to create AH from WC\n");
				return 1;
			}
		}
	}

	rdma_ack_cm_event(event);
	rdma_destroy_id(ctx->cm_id_control);
	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
int create_comm_struct(struct perftest_comm *comm,
		struct perftest_parameters *user_param)
{
	MAIN_ALLOC(comm->rdma_params, struct perftest_parameters, 1, return_error);
	memset(comm->rdma_params, 0, sizeof(struct perftest_parameters));

	comm->rdma_params->port		   	= user_param->port;
	comm->rdma_params->ai_family	   	= user_param->ai_family;
	comm->rdma_params->sockfd      		= -1;
	comm->rdma_params->gid_index   		= user_param->gid_index;
	comm->rdma_params->gid_index2 		= user_param->gid_index2;
	comm->rdma_params->use_rdma_cm 		= user_param->use_rdma_cm;
	comm->rdma_params->servername  		= user_param->servername;
	comm->rdma_params->machine 	   	= user_param->machine;
	comm->rdma_params->side		   	= LOCAL;
	comm->rdma_params->verb		   	= user_param->verb;
	comm->rdma_params->use_mcg	   	= user_param->use_mcg;
	comm->rdma_params->duplex	   	= user_param->duplex;
	comm->rdma_params->tos         		= DEF_TOS;
	comm->rdma_params->use_xrc	   	= user_param->use_xrc;
	comm->rdma_params->connection_type	= user_param->connection_type;
	comm->rdma_params->output      		= user_param->output;
	comm->rdma_params->report_per_port 	= user_param->report_per_port;
	comm->rdma_params->retry_count		= user_param->retry_count;
	comm->rdma_params->qp_timeout		= user_param->qp_timeout;
	comm->rdma_params->mr_per_qp		= user_param->mr_per_qp;
	comm->rdma_params->dlid			= user_param->dlid;
	comm->rdma_params->cycle_buffer         = user_param->cycle_buffer;
	comm->rdma_params->use_old_post_send	= user_param->use_old_post_send;
	comm->rdma_params->source_ip		= user_param->source_ip;
	comm->rdma_params->has_source_ip	= user_param->has_source_ip;
	comm->rdma_params->tph_mem_type	= user_param->tph_mem_type;
	comm->rdma_params->processing_hints	= user_param->processing_hints;
	comm->rdma_params->cpu_id		= user_param->cpu_id;
	comm->rdma_params->data_validation = user_param->data_validation;
	comm->rdma_params->memory_type		= MEMORY_HOST;
	comm->rdma_params->memory_create	= host_memory_create;
	comm->rdma_params->use_hugepages	= user_param->use_hugepages;

	if (user_param->use_rdma_cm) {

		MAIN_ALLOC(comm->rdma_ctx, struct pingpong_context, 1, free_rdma_params);
		memset(comm->rdma_ctx, 0, sizeof(struct pingpong_context));

		comm->rdma_params->tx_depth = 1;
		comm->rdma_params->rx_depth = 1;
		comm->rdma_params->connection_type = RC;
		comm->rdma_params->num_of_qps = 1;
		comm->rdma_params->verb	= SEND;
		comm->rdma_params->size = sizeof(struct pingpong_dest);
		comm->rdma_ctx->context = NULL;

		comm->rdma_ctx->memory = comm->rdma_params->memory_create(comm->rdma_params);
		if (comm->rdma_ctx->memory == NULL)
			goto free_rdma_ctx;

		MAIN_ALLOC(comm->rdma_ctx->mr, struct ibv_mr*, user_param->num_of_qps, free_memory_ctx);
		MAIN_ALLOC(comm->rdma_ctx->buf, void* , user_param->num_of_qps, free_mr);
		MAIN_ALLOC(comm->rdma_ctx->qp,struct ibv_qp*,comm->rdma_params->num_of_qps, free_buf);
		#ifdef HAVE_IBV_WR_API
		MAIN_ALLOC(comm->rdma_ctx->qpx,struct ibv_qp_ex*,comm->rdma_params->num_of_qps, free_qp);
		#endif
		#ifdef HAVE_DCS
		MAIN_ALLOC(comm->rdma_ctx->dci_stream_id,uint32_t, comm->rdma_params->num_of_qps, free_qpx);
		#endif
		comm->rdma_ctx->buff_size = user_param->cycle_buffer;

		if (create_rdma_resources(comm->rdma_ctx,comm->rdma_params)) {
			fprintf(stderr," Unable to create the resources needed by comm struct\n");
			goto free_mem;
		}
	}

	if ((user_param->counter_ctx) && (counters_open(user_param->counter_ctx,
		user_param->ib_devname, user_param->ib_port))) {
		fprintf(stderr," Unable to access performance counters\n");
		if (user_param->use_rdma_cm)
			goto free_mem;
		else
			goto free_rdma_params;
	}

	return SUCCESS;

free_mem: __attribute__((unused))
	#ifdef HAVE_DCS
	free(comm->rdma_ctx->dci_stream_id);
	#endif
// cppcheck-suppress unusedLabelConfiguration
free_qpx: __attribute__((unused))
	#ifdef HAVE_IBV_WR_API
	free(comm->rdma_ctx->qpx);
	#endif
// cppcheck-suppress unusedLabelConfiguration
free_qp:
	free(comm->rdma_ctx->qp);
free_buf:
	free(comm->rdma_ctx->buf);
free_mr:
	free(comm->rdma_ctx->mr);
free_memory_ctx:
	comm->rdma_ctx->memory->destroy(comm->rdma_ctx->memory);
free_rdma_ctx:
	free(comm->rdma_ctx);
free_rdma_params:
	free(comm->rdma_params);
return_error:
	return FAILURE;
}
/******************************************************************************
 *
 ******************************************************************************/
void dealloc_comm_struct(struct perftest_comm *comm,
		struct perftest_parameters *user_param)
{

	if (user_param->use_rdma_cm) {
		free(comm->rdma_ctx->mr);
		free(comm->rdma_ctx->buf);
		free(comm->rdma_ctx->qp);
		#ifdef HAVE_IBV_WR_API
		free(comm->rdma_ctx->qpx);
		#endif
		#ifdef HAVE_DCS
		free(comm->rdma_ctx->dci_stream_id);
		#endif
		if (comm->rdma_ctx->memory != NULL)
		{
			comm->rdma_ctx->memory->destroy(comm->rdma_ctx->memory);
			comm->rdma_ctx->memory = NULL;
		}
		free(comm->rdma_ctx);
	}

	free(comm->rdma_params);
}

/******************************************************************************
 *
 ******************************************************************************/
int establish_connection(struct perftest_comm *comm)
{

	if (comm->rdma_params->use_rdma_cm) {
		if (comm->rdma_params->machine == CLIENT) {
			if (rdma_client_connect(comm->rdma_ctx,comm->rdma_params)) {
				fprintf(stderr," Unable to perform rdma_client function\n");
				return 1;
			}
		} else {
			if (rdma_server_connect(comm->rdma_ctx,comm->rdma_params)) {
				fprintf(stderr," Unable to perform rdma_server function\n");
				return 1;
			}
		}
	} else {
		int (*ptr)(struct perftest_comm*);
		ptr = comm->rdma_params->servername ? &ethernet_client_connect : &ethernet_server_connect;

		if ((*ptr)(comm)) {
			fprintf(stderr,"Unable to open file descriptor for socket connection\n");
			return 1;
		}
	}
	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
int ctx_hand_shake_timeout(struct perftest_comm *comm,
		struct pingpong_dest *my_dest,
		struct pingpong_dest *rem_dest,
		enum comm_handshake_role role,
		unsigned int timeout_seconds)
{
	int (*read_func_ptr)(struct pingpong_dest *, struct perftest_comm *,
			enum comm_handshake_role,
			struct comm_deadline *);
	int (*write_func_ptr)(struct pingpong_dest *, struct perftest_comm *,
			struct comm_deadline *);
	struct comm_deadline deadline;
	struct comm_deadline *finite_deadline = NULL;

	if (role != COMM_HANDSHAKE_SETUP &&
	    role != COMM_HANDSHAKE_TERMINAL)
		return 1;

	if (comm->rdma_params->use_rdma_cm || comm->rdma_params->work_rdma_cm) {
		read_func_ptr  = &rdma_read_keys;
		write_func_ptr = &rdma_write_keys;

	} else {
		read_func_ptr  = &ethernet_read_keys;
		write_func_ptr = &ethernet_write_keys;

	}
	if (role == COMM_HANDSHAKE_SETUP || comm->rdma_params->servername) {
		if (comm_deadline_init(&deadline, timeout_seconds))
			return 1;
		finite_deadline = &deadline;
	}

	rem_dest->gid_index = my_dest->gid_index;
	/*
	 * Terminal read helpers intentionally ignore finite_deadline. Only the
	 * matching write leg is bounded.
	 */
	if (comm->rdma_params->servername) {
		if ((*write_func_ptr)(my_dest, comm, finite_deadline)) {
			fprintf(stderr," Unable to write to socket/rdma_cm\n");
			return 1;
		}
		if ((*read_func_ptr)(rem_dest, comm, role, finite_deadline)) {
			fprintf(stderr," Unable to read from socket/rdma_cm\n");
			return 1;
		}

		/*Server side will wait for the client side to reach the write function.*/
	} else {

		if ((*read_func_ptr)(rem_dest, comm, role, finite_deadline)) {
			fprintf(stderr," Unable to read to socket/rdma_cm\n");
			return 1;
		}
		if (role == COMM_HANDSHAKE_TERMINAL) {
			if (comm_deadline_init(&deadline, timeout_seconds))
				return 1;
			finite_deadline = &deadline;
		}
		if ((*write_func_ptr)(my_dest, comm, finite_deadline)) {
			fprintf(stderr," Unable to write from socket/rdma_cm\n");
			return 1;
		}
	}

	return 0;
}

int ctx_hand_shake(struct perftest_comm *comm,
		struct pingpong_dest *my_dest,
		struct pingpong_dest *rem_dest)
{
	return ctx_hand_shake_timeout(comm, my_dest, rem_dest,
			COMM_HANDSHAKE_SETUP, COMM_EXCHANGE_TIMEOUT_SEC);
}

int ctx_hand_shake_terminal(struct perftest_comm *comm,
		struct pingpong_dest *my_dest,
		struct pingpong_dest *rem_dest)
{
	return ctx_hand_shake_timeout(comm, my_dest, rem_dest,
			COMM_HANDSHAKE_TERMINAL,
			COMM_EXCHANGE_TIMEOUT_SEC);
}





/******************************************************************************
 *
 ******************************************************************************/
int ctx_xchg_data_ethernet( struct perftest_comm *comm,
		void *my_data,
		void *rem_data,int size)
{
	if (comm->rdma_params->servername) {
		if (ethernet_write_data(comm, (char *) my_data, size)) {
			fprintf(stderr," Unable to write to socket/rdma_cm\n");
			return 1;
		}

		if (ethernet_read_data(comm, (char *) rem_data, size)) {
			fprintf(stderr," Unable to read from socket/rdma_cm\n");
			return 1;
		}

		/*Server side will wait for the client side to reach the write function.*/
	} else {

		if (ethernet_read_data(comm, (char *) rem_data, size)) {
			fprintf(stderr," Unable to read to socket/rdma_cm\n");
			return 1;
		}

		if (ethernet_write_data(comm, (char *) my_data, size)) {
			fprintf(stderr," Unable to write from socket/rdma_cm\n");
			return 1;
		}
	}
	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
int ctx_xchg_data_rdma( struct perftest_comm *comm,
		void *my_data,
		void *rem_data,int size)
{
	if (comm->rdma_params->servername) {
		if (rdma_write_data(my_data,comm,size)) {
			fprintf(stderr," Unable to write to socket/rdma_cm\n");
			return 1;
		}

		if (rdma_read_data(rem_data,comm,size)) {
			fprintf(stderr," Unable to read from socket/rdma_cm\n");
			return 1;
		}

		/*Server side will wait for the client side to reach the write function.*/
	} else {

		if (rdma_read_data(rem_data,comm,size)) {
			fprintf(stderr," Unable to read to socket/rdma_cm\n");
			return 1;
		}

		if (rdma_write_data(my_data,comm,size)) {
			fprintf(stderr," Unable to write from socket/rdma_cm\n");
			return 1;
		}
	}
	return 0;
}

static int comm_deadline_init(struct comm_deadline *deadline,
		unsigned int timeout_seconds)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now)) {
		perror("clock_gettime");
		return 1;
	}
	deadline->warning = now;
	deadline->expires = now;
	deadline->warning.tv_sec += COMM_EXCHANGE_WARNING_SEC;
	deadline->expires.tv_sec += timeout_seconds;
	deadline->timeout_seconds = timeout_seconds;
	deadline->warning_enabled = timeout_seconds > COMM_EXCHANGE_WARNING_SEC;
	deadline->enabled = 1;
	return 0;
}

static int comm_timespec_remaining_ms(const struct timespec *expires)
{
	struct timespec now;
	time_t seconds;
	long nanoseconds;
	uint64_t milliseconds;

	if (!expires)
		return -1;
	if (clock_gettime(CLOCK_MONOTONIC, &now)) {
		perror("clock_gettime");
		return -2;
	}
	seconds = expires->tv_sec - now.tv_sec;
	nanoseconds = expires->tv_nsec - now.tv_nsec;
	if (nanoseconds < 0) {
		seconds--;
		nanoseconds += 1000000000L;
	}
	if (seconds < 0 || (!seconds && !nanoseconds))
		return 0;
	milliseconds = (uint64_t)seconds * 1000;
	milliseconds += (nanoseconds + 999999L) / 1000000L;
	if (milliseconds > INT_MAX)
		return INT_MAX;
	return milliseconds;
}

static int comm_deadline_remaining_ms(const struct comm_deadline *deadline)
{
	if (!deadline || !deadline->enabled)
		return -1;
	return comm_timespec_remaining_ms(&deadline->expires);
}

static int comm_deadline_warning_remaining_ms(
		const struct comm_deadline *deadline)
{
	if (!deadline || !deadline->warning_enabled)
		return -1;
	return comm_timespec_remaining_ms(&deadline->warning);
}

static int comm_deadline_next_ms(struct comm_deadline *deadline)
{
	int remaining;
	int warning;

	remaining = comm_deadline_remaining_ms(deadline);
	if (remaining <= 0)
		return remaining;
	warning = comm_deadline_warning_remaining_ms(deadline);
	if (warning == -2)
		return -2;
	if (warning >= 0 && warning < remaining)
		return warning;
	return remaining;
}

static int comm_deadline_warning_due(struct comm_deadline *deadline)
{
	int remaining;

	if (!deadline || !deadline->warning_enabled)
		return 0;
	remaining = comm_deadline_warning_remaining_ms(deadline);
	if (remaining == -2) {
		deadline->warning_enabled = 0;
		return -1;
	}
	if (remaining)
		return 0;
	deadline->warning_enabled = 0;
	return 1;
}

static int comm_poll_cq(struct ibv_cq *cq,
		struct ibv_wc *wc,
		struct comm_deadline *deadline, const char *operation)
{
	int remaining;
	int warning;
	int ne;

	for (;;) {
		ne = ibv_poll_cq(cq, 1, wc);
		if (ne > 0)
			return 0;
		if (ne < 0) {
			fprintf(stderr, "%s CQ poll failed: %d\n", operation,
				ne);
			return 1;
		}
		remaining = comm_deadline_remaining_ms(deadline);
		if (remaining == -2)
			return 1;
		if (!remaining) {
			fprintf(stderr,
				"Timeout waiting for RDMA %s completion\n",
				operation);
			return 1;
		}
		warning = comm_deadline_warning_due(deadline);
		if (warning < 0)
			return 1;
		if (warning)
			fprintf(stderr, "Still waiting for RDMA %s completion "
				"after %u min; timeout is %u min.\n",
				operation, COMM_EXCHANGE_WARNING_SEC / 60,
				deadline->timeout_seconds / 60);
		usleep(2000);
	}
}

static int comm_terminal_timer_start(struct timespec *start,
		struct comm_deadline *warning)
{
	if (clock_gettime(CLOCK_MONOTONIC, start)) {
		perror("clock_gettime");
		warning->enabled = 0;
		return 1;
	}
	warning->expires = *start;
	warning->expires.tv_sec += COMM_EXCHANGE_WARNING_SEC;
	warning->enabled = 1;
	return 0;
}

static void comm_terminal_timer_reset(struct comm_deadline *warning)
{
	if (clock_gettime(CLOCK_MONOTONIC, &warning->expires)) {
		perror("clock_gettime");
		warning->enabled = 0;
		return;
	}
	warning->expires.tv_sec += COMM_EXCHANGE_WARNING_SEC;
	warning->enabled = 1;
}

static void comm_terminal_warn(const struct timespec *start,
		struct comm_deadline *warning)
{
	struct timespec now;
	time_t elapsed;

	if (clock_gettime(CLOCK_MONOTONIC, &now)) {
		perror("clock_gettime");
		warning->enabled = 0;
		return;
	}
	elapsed = now.tv_sec - start->tv_sec;
	if (now.tv_nsec < start->tv_nsec)
		elapsed--;
	fprintf(stderr, "Still waiting for the peer to finish "
		"(%llu min elapsed). To detect stalls, enable "
		"--progress_heartbeat on both peers for the next run.\n",
		(unsigned long long)elapsed / 60);
	warning->expires = now;
	warning->expires.tv_sec += COMM_EXCHANGE_WARNING_SEC;
	warning->enabled = 1;
}

static int comm_poll_cq_terminal(struct ibv_cq *cq, struct ibv_wc *wc)
{
	struct comm_deadline warning;
	struct timespec start;
	int remaining;
	int ne;

	comm_terminal_timer_start(&start, &warning);
	for (;;) {
		ne = ibv_poll_cq(cq, 1, wc);
		if (ne > 0)
			return 0;
		if (ne < 0) {
			fprintf(stderr, "RECV CQ poll failed: %d\n", ne);
			return 1;
		}
		remaining = comm_deadline_remaining_ms(&warning);
		if (!remaining)
			comm_terminal_warn(&start, &warning);
		else if (remaining == -2)
			warning.enabled = 0;
		usleep(2000);
	}
}

static int comm_wait_socket(int fd, short events,
		struct comm_deadline *deadline, const char *operation)
{
	struct pollfd pollfd;
	int remaining;
	int warning;
	int ret;

	pollfd.fd = fd;
	pollfd.events = events;
	for (;;) {
		remaining = comm_deadline_next_ms(deadline);
		if (remaining == -2)
			return 1;
		if (!remaining && !comm_deadline_remaining_ms(deadline)) {
			fprintf(stderr, "Timeout waiting for %s\n", operation);
			return 1;
		}
		ret = poll(&pollfd, 1, remaining);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0) {
			perror("poll");
			return 1;
		}
		if (!ret) {
			warning = comm_deadline_warning_due(deadline);
			if (warning < 0)
				return 1;
			if (warning) {
				fprintf(stderr, "Still waiting for socket %s "
					"after %u min; timeout is %u min.\n",
					operation,
					COMM_EXCHANGE_WARNING_SEC / 60,
					deadline->timeout_seconds / 60);
				continue;
			}
			fprintf(stderr, "Timeout waiting for socket %s\n",
				operation);
			return 1;
		}
		if (pollfd.revents & events)
			return 0;
		if (events == POLLIN && (pollfd.revents & POLLHUP))
			return 0;
		fprintf(stderr, "Socket %s failed, revents %#x\n", operation,
			pollfd.revents);
		return 1;
	}
}

static int rdma_cm_get_event_timeout(struct rdma_event_channel *channel,
		struct rdma_cm_event **event, struct comm_deadline *deadline,
		const char *operation)
{
	struct pollfd pollfd;
	int remaining;
	int warning;
	int ret;

	pollfd.fd = channel->fd;
	pollfd.events = POLLIN;
	for (;;) {
		remaining = comm_deadline_next_ms(deadline);
		if (remaining == -2)
			return 1;
		if (!remaining && !comm_deadline_remaining_ms(deadline)) {
			fprintf(stderr, "Timeout waiting for %s\n", operation);
			return 1;
		}
		ret = poll(&pollfd, 1, remaining);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0) {
			perror("poll");
			return 1;
		}
		if (!ret) {
			warning = comm_deadline_warning_due(deadline);
			if (warning < 0)
				return 1;
			if (warning) {
				fprintf(stderr, "Still waiting for RDMA CM %s "
					"event after %u min; timeout is "
					"%u min.\n", operation,
					COMM_EXCHANGE_WARNING_SEC / 60,
					deadline->timeout_seconds / 60);
				continue;
			}
			fprintf(stderr, "Timeout waiting for "
				"RDMA CM %s event\n", operation);
			return 1;
		}
		if (pollfd.revents & POLLIN)
			break;
		fprintf(stderr, "RDMA CM %s event wait failed, revents %#x\n",
			operation, pollfd.revents);
		return 1;
	}

	if (rdma_get_cm_event(channel, event)) {
		fprintf(stderr, "rdma_get_cm_event failed\n");
		return 1;
	}

	return 0;
}

static int comm_socket_write(int fd, const void *buffer, size_t size,
		struct comm_deadline *deadline)
{
	const char *data = buffer;
	size_t offset = 0;
	ssize_t ret;
	int flags = MSG_DONTWAIT;

#ifdef MSG_NOSIGNAL
	flags |= MSG_NOSIGNAL;
#endif
	while (offset < size) {
		if (comm_wait_socket(fd, POLLOUT, deadline, "write"))
			return 1;
		ret = send(fd, data + offset, size - offset, flags);
		if (ret < 0 && (errno == EINTR || errno == EAGAIN ||
			    errno == EWOULDBLOCK))
			continue;
		if (ret <= 0) {
			perror("socket write");
			return 1;
		}
		offset += ret;
	}
	return 0;
}

static int comm_socket_read(int fd, void *buffer, size_t size,
		struct comm_deadline *deadline)
{
	char *data = buffer;
	size_t offset = 0;
	ssize_t ret;

	while (offset < size) {
		if (comm_wait_socket(fd, POLLIN, deadline, "read"))
			return 1;
		ret = recv(fd, data + offset, size - offset, MSG_DONTWAIT);
		if (ret < 0 && (errno == EINTR || errno == EAGAIN ||
			    errno == EWOULDBLOCK))
			continue;
		if (ret < 0) {
			perror("socket read");
			return 1;
		}
		if (!ret) {
			fprintf(stderr, "Socket closed during read\n");
			return 1;
		}
		offset += ret;
	}
	return 0;
}

static int comm_socket_read_terminal(int fd, void *buffer, size_t size)
{
	struct comm_deadline warning;
	struct timespec start;
	struct pollfd pollfd;
	char *data = buffer;
	size_t offset = 0;
	ssize_t received;
	int remaining;
	int ret;
	int warnings_enabled;

	warnings_enabled = !comm_terminal_timer_start(&start, &warning);
	pollfd.fd = fd;
	pollfd.events = POLLIN;
	while (offset < size) {
		remaining = comm_deadline_remaining_ms(&warning);
		if (remaining == -2) {
			warning.enabled = 0;
			warnings_enabled = 0;
			remaining = -1;
		}
		ret = poll(&pollfd, 1, remaining);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0) {
			perror("poll");
			return 1;
		}
		if (!ret) {
			comm_terminal_warn(&start, &warning);
			continue;
		}
		if (!(pollfd.revents & (POLLIN | POLLHUP))) {
			fprintf(stderr, "Socket read failed, revents %#x\n",
				pollfd.revents);
			return 1;
		}
		received = recv(fd, data + offset, size - offset,
				MSG_DONTWAIT);
		if (received < 0 && (errno == EINTR || errno == EAGAIN ||
				    errno == EWOULDBLOCK))
			continue;
		if (received < 0) {
			perror("socket read");
			return 1;
		}
		if (!received) {
			fprintf(stderr, "Socket closed during terminal read\n");
			return 1;
		}
		offset += received;
		if (offset < size && warnings_enabled)
			comm_terminal_timer_reset(&warning);
	}
	return 0;
}

static int rdma_read_data_deadline(void *data, struct perftest_comm *comm,
		int size, struct comm_deadline *deadline)
{
	struct ibv_wc wc;

	if (comm_poll_cq(comm->rdma_ctx->recv_cq, &wc,
			 deadline, "RECV"))
		return 1;
	if (wc.status || !(wc.opcode & IBV_WC_RECV) ||
	    wc.wr_id != SYNC_SPEC_ID) {
		fprintf(stderr, "Bad wc status -- %d -- %d\n",
			(int)wc.status, (int)wc.wr_id);
		return 1;
	}
	memcpy(data, comm->rdma_ctx->buf[0], size);
	if (post_one_recv_wqe(comm->rdma_ctx)) {
		fprintf(stderr, "Couldn't post recv\n");
		return 1;
	}
	return 0;
}

static int rdma_write_data_deadline(void *data, struct perftest_comm *comm,
		int size, struct comm_deadline *deadline)
{
	struct ibv_send_wr wr;
	struct ibv_send_wr *bad_wr;
	struct ibv_sge list;
	struct ibv_wc wc;

	memcpy(comm->rdma_ctx->buf[0], data, size);
	list.addr = (uintptr_t)comm->rdma_ctx->buf[0];
	list.length = size;
	list.lkey = comm->rdma_ctx->mr[0]->lkey;
	memset(&wr, 0, sizeof(wr));
	wr.wr_id = SYNC_SPEC_ID;
	wr.sg_list = &list;
	wr.num_sge = 1;
	wr.opcode = IBV_WR_SEND;
	wr.send_flags = IBV_SEND_SIGNALED;
	if (ibv_post_send(comm->rdma_ctx->qp[0], &wr, &bad_wr)) {
		fprintf(stderr, "Function ibv_post_send failed\n");
		return 1;
	}
	if (comm_poll_cq(comm->rdma_ctx->send_cq, &wc,
			 deadline, "SEND"))
		return 1;
	if (wc.status || wc.opcode != IBV_WC_SEND ||
	    wc.wr_id != SYNC_SPEC_ID) {
		fprintf(stderr, "Bad wc status %d\n", (int)wc.status);
		return 1;
	}
	return 0;
}

/* Keep the length and every chunk within one negotiation deadline. */
static int transfer_chunks(struct perftest_comm *comm, char *buf, size_t size,
		bool send_data, struct comm_deadline *deadline)
{
	int fd = comm->rdma_params->sockfd;
	int rdma = comm->rdma_params->use_rdma_cm ||
		   comm->rdma_params->work_rdma_cm;
	int rc;

	while (size) {
		int chunk = MIN(size, (size_t)KV_BUF_SIZE);

		if (send_data && rdma)
			rc = rdma_write_data_deadline(buf, comm, chunk,
						      deadline);
		else if (rdma)
			rc = rdma_read_data_deadline(buf, comm, chunk,
						     deadline);
		else if (send_data)
			rc = comm_socket_write(fd, buf, chunk, deadline);
		else
			rc = comm_socket_read(fd, buf, chunk, deadline);
		if (rc)
			return FAILURE;
		buf += chunk;
		size -= chunk;
	}
	return SUCCESS;
}

static int exchange_setup_data(struct perftest_comm *comm,
		void *local, size_t tx_size, void *remote, size_t rx_size,
		struct comm_deadline *deadline)
{
	if (comm->rdma_params->servername)
		return transfer_chunks(comm, local, tx_size, true, deadline) ||
		       transfer_chunks(comm, remote, rx_size, false, deadline);
	return transfer_chunks(comm, remote, rx_size, false, deadline) ||
	       transfer_chunks(comm, local, tx_size, true, deadline);
}

int ctx_xchg_data_chunked(struct perftest_comm *comm, void *my_data,
		size_t my_size, void **out_rem_data, size_t *out_rem_size)
{
	struct comm_deadline deadline;
	uint32_t my_len = htonl(my_size), rem_len;
	size_t rem_size;
	char *rem_buf;

	if (comm_deadline_init(&deadline, COMM_EXCHANGE_TIMEOUT_SEC))
		return FAILURE;
	if (exchange_setup_data(comm, &my_len, sizeof(my_len),
				&rem_len, sizeof(rem_len), &deadline))
		return FAILURE;
	rem_size = ntohl(rem_len);
	rem_buf = malloc(rem_size + 1);
	if (!rem_buf)
		return FAILURE;

	if (exchange_setup_data(comm, my_data, my_size, rem_buf, rem_size,
				&deadline)) {
		free(rem_buf);
		return FAILURE;
	}

	rem_buf[rem_size] = '\0';
	*out_rem_data = rem_buf;
	*out_rem_size = rem_size;
	return SUCCESS;
}

int ctx_xchg_data(struct perftest_comm *comm,
		void *my_data, void *rem_data, int size)
{
	struct comm_deadline deadline;

	if (comm_deadline_init(&deadline, COMM_EXCHANGE_TIMEOUT_SEC))
		return 1;
	return exchange_setup_data(comm, my_data, size, rem_data, size,
				   &deadline);
}


/******************************************************************************
 *
 ******************************************************************************/
int rdma_read_data(void *data,
		struct perftest_comm *comm, int size)
{
	return rdma_read_data_deadline(data, comm, size, NULL);
}

/******************************************************************************
 *
 ******************************************************************************/
int rdma_write_data(void *data,
		struct perftest_comm *comm, int size)
{
	struct comm_deadline deadline;

	if (comm_deadline_init(&deadline, COMM_EXCHANGE_TIMEOUT_SEC))
		return 1;
	return rdma_write_data_deadline(data, comm, size, &deadline);
}

/******************************************************************************
 *
 ******************************************************************************/
int ethernet_write_data(struct perftest_comm *comm, char *msg, size_t size)
{
	struct comm_deadline deadline;

	if (comm_deadline_init(&deadline, COMM_EXCHANGE_TIMEOUT_SEC))
		return 1;
	if (comm_socket_write(comm->rdma_params->sockfd, msg, size,
			&deadline)) {
		fprintf(stderr, "Couldn't send reports\n");
		return 1;
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
int ethernet_read_data(struct perftest_comm *comm, char *recv_msg, size_t size)
{
	if (comm_socket_read(comm->rdma_params->sockfd, recv_msg, size, NULL)) {
		fprintf(stderr, "ethernet_read_data: Couldn't read reports\n");
		return 1;
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
/* Report reads may span the entire test. Bound only the write. */
static int exchange_report(struct perftest_comm *comm,
			   void *my_data, void *rem_data, int size)
{
	if (comm->rdma_params->use_rdma_cm || comm->rdma_params->work_rdma_cm) {
		if (ctx_xchg_data_rdma(comm,my_data,rem_data,size))
			return 1;
	} else {
		if (ctx_xchg_data_ethernet(comm,my_data,rem_data,size))
			return 1;
	}

	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
void xchg_bw_reports (struct perftest_comm *comm, struct bw_report_data *my_bw_rep,
		struct bw_report_data *rem_bw_rep, float remote_version)
{
	struct bw_report_data temp;
	int size;

	temp.size = hton_long(my_bw_rep->size);

	if ( remote_version >= 5.33 )
		temp.iters = hton_long(my_bw_rep->iters);
	else
		temp.iters = hton_int(my_bw_rep->iters);

	temp.bw_peak = hton_double(my_bw_rep->bw_peak);
	temp.bw_avg = hton_double(my_bw_rep->bw_avg);
	temp.bw_avg_p1 = hton_double(my_bw_rep->bw_avg_p1);
	temp.bw_avg_p2 = hton_double(my_bw_rep->bw_avg_p2);
	temp.msgRate_avg = hton_double(my_bw_rep->msgRate_avg);
	temp.msgRate_avg_p1 = hton_double(my_bw_rep->msgRate_avg_p1);
	temp.msgRate_avg_p2 = hton_double(my_bw_rep->msgRate_avg_p2);

	/*******************Exchange Reports*******************/
	if (exchange_report(comm, &temp.size,
			&rem_bw_rep->size, sizeof(unsigned long))) {
		fprintf(stderr," Failed to exchange data between server and clients\n");
		exit(1);
	}

	size = (remote_version >= 5.33) ? sizeof(uint64_t) : sizeof(int);

	if (exchange_report(comm, &temp.iters,
			&rem_bw_rep->iters, size)) {
		fprintf(stderr," Failed to exchange data between server and clients\n");
		exit(1);
	}
	if (exchange_report(comm, &temp.bw_peak,
			&rem_bw_rep->bw_peak, sizeof(double))) {
		fprintf(stderr," Failed to exchange data between server and clients\n");
		exit(1);
	}
	if (exchange_report(comm, &temp.bw_avg,
			&rem_bw_rep->bw_avg, sizeof(double))) {
		fprintf(stderr," Failed to exchange data between server and clients\n");
		exit(1);
	}
	if (exchange_report(comm, &temp.msgRate_avg,
			&rem_bw_rep->msgRate_avg, sizeof(double))) {
		fprintf(stderr," Failed to exchange data between server and clients\n");
		exit(1);
	}

	/*exchange data for report per port feature. should keep compatibility*/
	if (comm->rdma_params->report_per_port) {
		if (exchange_report(comm, &temp.bw_avg_p1,
				&rem_bw_rep->bw_avg_p1, sizeof(double))) {
			fprintf(stderr," Failed to exchange data between server and clients\n");
			exit(1);
		}
		if (exchange_report(comm, &temp.msgRate_avg_p1,
				&rem_bw_rep->msgRate_avg_p1, sizeof(double))) {
			fprintf(stderr," Failed to exchange data between server and clients\n");
			exit(1);
		}
		if (exchange_report(comm, &temp.bw_avg_p2,
				&rem_bw_rep->bw_avg_p2, sizeof(double))) {
			fprintf(stderr," Failed to exchange data between server and clients\n");
			exit(1);
		}
		if (exchange_report(comm, &temp.msgRate_avg_p2,
				&rem_bw_rep->msgRate_avg_p2, sizeof(double))) {
			fprintf(stderr," Failed to exchange data between server and clients\n");
			exit(1);
		}
	}
	// cppcheck-suppress selfAssignment
	rem_bw_rep->size = hton_long(rem_bw_rep->size);

	if ( remote_version >= 5.33 ) {
		// cppcheck-suppress selfAssignment
		rem_bw_rep->iters = hton_long(rem_bw_rep->iters);
	}
	else {
		rem_bw_rep->iters = hton_int(rem_bw_rep->iters);
	}
	// cppcheck-suppress selfAssignment
	rem_bw_rep->bw_peak = hton_double(rem_bw_rep->bw_peak);
	// cppcheck-suppress selfAssignment
	rem_bw_rep->bw_avg = hton_double(rem_bw_rep->bw_avg);
	// cppcheck-suppress selfAssignment
	rem_bw_rep->bw_avg_p1 = hton_double(rem_bw_rep->bw_avg_p1);
	// cppcheck-suppress selfAssignment
	rem_bw_rep->bw_avg_p2 = hton_double(rem_bw_rep->bw_avg_p2);
	// cppcheck-suppress selfAssignment
	rem_bw_rep->msgRate_avg = hton_double(rem_bw_rep->msgRate_avg);
	// cppcheck-suppress selfAssignment
	rem_bw_rep->msgRate_avg_p1 = hton_double(rem_bw_rep->msgRate_avg_p1);
	// cppcheck-suppress selfAssignment
	rem_bw_rep->msgRate_avg_p2 = hton_double(rem_bw_rep->msgRate_avg_p2);

}

/******************************************************************************
 *
 ******************************************************************************/
void ctx_print_pingpong_data(struct pingpong_dest *element,
		struct perftest_comm *comm)
{
	int is_there_mgid,local_mgid,remote_mgid;

	/* use dlid value from user (if user specified and only on the remote side) */
	uint16_t dlid = (comm->rdma_params->dlid && comm->rdma_params->side == REMOTE) ?
				comm->rdma_params->dlid : element->lid;

	if (comm->rdma_params->output != FULL_VERBOSITY)
		return;
	/*First of all we print the basic format.*/
	printf(BASIC_ADDR_FMT, sideArray[comm->rdma_params->side], dlid, element->qpn, element->psn);

	switch (comm->rdma_params->verb) {
		case READ  : printf(READ_FMT,element->out_reads);
		case WRITE : printf(RDMA_FMT,element->rkey,element->vaddr);
		default : ;
	}

	if (comm->rdma_params->use_xrc) {
		printf(XRC_FMT,element->srqn);
	} else if (comm->rdma_params->connection_type == DC){
		printf(DC_FMT,element->srqn);
	}

	putchar('\n');

	local_mgid    = (comm->rdma_params->side == LOCAL)  && (comm->rdma_params->machine == SERVER);
	remote_mgid   = (comm->rdma_params->side == REMOTE)  && (comm->rdma_params->machine == CLIENT);
	is_there_mgid =  comm->rdma_params->duplex || remote_mgid || local_mgid;

	if ((comm->rdma_params->gid_index > -1 || (comm->rdma_params->use_mcg && is_there_mgid)) && comm->rdma_params->connection_type != RawEth) {

		printf(PERF_GID_FMT,gidArray[comm->rdma_params->use_mcg && is_there_mgid],
				element->gid.raw[0], element->gid.raw[1],
				element->gid.raw[2], element->gid.raw[3],
				element->gid.raw[4], element->gid.raw[5],
				element->gid.raw[6], element->gid.raw[7],
				element->gid.raw[8], element->gid.raw[9],
				element->gid.raw[10],element->gid.raw[11],
				element->gid.raw[12],element->gid.raw[13],
				element->gid.raw[14],element->gid.raw[15]);
	}
}

/******************************************************************************
 *
 ******************************************************************************/
int ctx_close_connection(struct perftest_comm *comm,
		struct pingpong_dest *my_dest,
		struct pingpong_dest *rem_dest)
{
	/*Signal client is finished.*/
	if (ctx_hand_shake(comm,my_dest,rem_dest)) {
		return 1;
	}

	if (!comm->rdma_params->use_rdma_cm && !comm->rdma_params->work_rdma_cm) {
		close(comm->rdma_params->sockfd);
		return 0;
	}

	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
void exchange_versions(struct perftest_comm *user_comm, struct perftest_parameters *user_param)
{
	if (!user_param->dont_xchg_versions) {
		if (ctx_xchg_data(user_comm, &user_param->version,
				&user_param->rem_version,
				sizeof(user_param->rem_version))) {
			fprintf(stderr," Failed to exchange data between server and clients\n");
			exit(1);
		}
	}
}

/******************************************************************************
 *
 ******************************************************************************/
void check_version_compatibility(struct perftest_parameters *user_param)
{
	if (user_param->dont_xchg_versions &&
	    user_param->progress_heartbeat)
		return;
	if ((atof(user_param->rem_version) < 5.70))
	{
		fprintf(stderr, "Current implementation is not compatible with versions older than 5.70\n");
		exit(1);
	}
}

/******************************************************************************
 *
 ******************************************************************************/
void check_sys_data(struct perftest_comm *user_comm, struct perftest_parameters *user_param)
{
	int rem_cycle_buffer = 0;
	int rem_cache_line_size = 0;

	int m_cycle_buffer = hton_int(user_param->cycle_buffer);
	int m_cache_line_size = hton_int(user_param->cache_line_size);

	/*keep compatibility between older versions, without this feature.*/
	if ( !(atof(user_param->rem_version) >= 5.32) ) {
		return;
	}

	if (!user_param->dont_xchg_versions) {
		if (ctx_xchg_data(user_comm, &m_cycle_buffer,
				&rem_cycle_buffer,
				sizeof(user_param->cycle_buffer))) {
			fprintf(stderr," Failed to exchange Page Size data between server and client\n");
			exit(1);
		}
		if (ctx_xchg_data(user_comm, &m_cache_line_size,
				&rem_cache_line_size,
				sizeof(user_param->cache_line_size))) {
			fprintf(stderr," Failed to exchange Cache Line Size data between server and client\n");
			exit(1);
		}
	}

	rem_cycle_buffer = ntoh_int(rem_cycle_buffer);
	rem_cache_line_size = ntoh_int(rem_cache_line_size);

	/*take the max and update user_param*/
	user_param->cycle_buffer = (rem_cycle_buffer > user_param->cycle_buffer) ? rem_cycle_buffer : user_param->cycle_buffer;
	user_param->cache_line_size = (rem_cache_line_size > user_param->cache_line_size) ? rem_cache_line_size : user_param->cache_line_size;

	/*update user_comm as well*/
	if (user_param->use_rdma_cm) {
		user_comm->rdma_ctx->buff_size = user_param->cycle_buffer;
	}

}

/******************************************************************************
 *
 ******************************************************************************/
int check_mtu(struct ibv_context *context,struct perftest_parameters *user_param, struct perftest_comm *user_comm) {
	int curr_mtu, rem_mtu;
	char cur[sizeof(int)];
	char rem[sizeof(int)];
	int size_of_cur;
	float rem_vers = atof(user_param->rem_version);

	if (user_param->connection_type == RawEth) {
		if (set_eth_mtu(user_param) != 0 ) {
			fprintf(stderr, " Couldn't set Eth MTU\n");
			return FAILURE;
		}
	} else {
		curr_mtu = (int) (set_mtu(context,user_param->ib_port,user_param->mtu));
		if (!user_param->dont_xchg_versions) {
			/*add mtu set in remote node from version 5.1 and above*/
			if (rem_vers >= 5.1 ) {
				sprintf(cur,"%d",curr_mtu);

				/*fix a buffer overflow issue in ppc.*/
				size_of_cur = (rem_vers >= 5.31) ? sizeof(char[2]) : sizeof(int);

				if (ctx_xchg_data(user_comm, cur, rem,
						size_of_cur)) {
					fprintf(stderr," Failed to exchange data between server and clients\n");
					exit(1);
				}
				rem_mtu = (int) strtol(rem, (char **)NULL, 10);
				user_param->curr_mtu = (enum ibv_mtu)((valid_mtu_size(rem_mtu) && (curr_mtu > rem_mtu)) ? rem_mtu : curr_mtu);
			} else {
				user_param->curr_mtu = (enum ibv_mtu)(curr_mtu);
			}
		} else {
			user_param->curr_mtu = (enum ibv_mtu)(curr_mtu);
		}
	}

	if (user_param->connection_type == UD && user_param->size > MTU_SIZE(user_param->curr_mtu)) {
		if (user_param->test_method == RUN_ALL || !user_param->req_size) {
			fprintf(stderr," Max msg size in UD is MTU %lu\n",MTU_SIZE(user_param->curr_mtu));
			fprintf(stderr," Changing to this MTU\n");
			user_param->size = MTU_SIZE(user_param->curr_mtu);
		}
		else
		{
			fprintf(stderr," Max message size in UD cannot be greater than MTU \n");
			return FAILURE;
		}
	} else if (user_param->connection_type == RawEth) {
		/* checking msg size in raw ethernet */
		if (user_param->size > user_param->curr_mtu) {
			fprintf(stderr," Max msg size in RawEth is MTU %d\n",user_param->curr_mtu);
			fprintf(stderr," Changing msg size to this MTU\n");
			user_param->size = user_param->curr_mtu;
		} else if (user_param->size < RAWETH_MIN_MSG_SIZE) {
			printf(" Min msg size for RawEth is 64B - changing msg size to 64 \n");
			user_param->size = RAWETH_MIN_MSG_SIZE;
		}
	} else if (user_param->connection_type == SRD) {
		if (user_param->verb == SEND || user_param->verb == SEND_IMM) {
			struct ibv_port_attr port_attr;

			if (ibv_query_port(context, user_param->ib_port, &port_attr)) {
				fprintf(stderr, " Error when trying to query port\n");
				exit(1);
			}

			//coverity[uninit_use]
			if (user_param->size > port_attr.max_msg_sz) {
				if (user_param->test_method == RUN_ALL || !user_param->req_size) {
					fprintf(stderr, " Max msg size is %u\n",
						port_attr.max_msg_sz);
					fprintf(stderr, " Changing to this size\n");
					user_param->size = port_attr.max_msg_sz;
				} else {
					fprintf(stderr," Max message size in SRD cannot be greater than %u \n",
						port_attr.max_msg_sz);
					return FAILURE;
				}
			}
		} else if (user_param->verb == READ || user_param->verb == WRITE || user_param->verb == WRITE_IMM) {
#ifdef HAVE_SRD
			struct efadv_device_attr efa_device_attr = {0};

			if (efadv_query_device(context, &efa_device_attr, sizeof(efa_device_attr))) {
				fprintf(stderr, " Error when trying to query EFA device\n");
				exit(1);
			}

			if (user_param->verb == READ) {
#ifdef HAVE_SRD_WITH_RDMA_READ
				if (!(efa_device_attr.device_caps & EFADV_DEVICE_ATTR_CAPS_RDMA_READ)) {
					fprintf(stderr, "Read verb is not supported with this EFA device\n");
					exit(1);
				}
#else
				fprintf(stderr, "SRD connection not possible in READ verb\n");
				exit(1);
#endif
			} else if (user_param->verb == WRITE || user_param->verb == WRITE_IMM) {
#ifdef HAVE_SRD_WITH_RDMA_WRITE
				if (!(efa_device_attr.device_caps & EFADV_DEVICE_ATTR_CAPS_RDMA_WRITE)) {
					fprintf(stderr, "Write verb is not supported with this EFA device\n");
					exit(1);
				}
#else
				fprintf(stderr, "SRD connection not possible in WRITE verb\n");
				exit(1);
#endif
			}

			if (user_param->size > efa_device_attr.max_rdma_size) {
				if (user_param->test_method == RUN_ALL || !user_param->req_size) {
					fprintf(stderr, " Max RDMA request size is %u\n",
						efa_device_attr.max_rdma_size);
					fprintf(stderr, " Changing to this size\n");
					user_param->size = efa_device_attr.max_rdma_size;
				} else {
					fprintf(stderr, " Max RDMA request size in SRD cannot be greater than %u\n",
						efa_device_attr.max_rdma_size);
					return FAILURE;
				}
			}
#else
			fprintf(stderr, "SRD connection was not found\n");
			exit(1);
#endif
		}
	}

	return SUCCESS;
}

/******************************************************************************
*
******************************************************************************/
int ctx_check_gid_compatibility(struct pingpong_dest *my_dest,
		struct pingpong_dest *rem_dest)
{
	int gid_type1, gid_type2;

	/*ipv4 - 1 , ipv6 - 0 */
	gid_type1 = ipv6_addr_v4mapped((struct in6_addr *)my_dest->gid.raw);
	gid_type2 = ipv6_addr_v4mapped((struct in6_addr *)rem_dest->gid.raw);

	if (gid_type1 != gid_type2)
		return 1;

	return 0;
}


/******************************************************************************
*
******************************************************************************/
int rdma_cm_get_rdma_address(struct perftest_parameters *user_param,
		struct rdma_addrinfo *hints, struct rdma_addrinfo **rai)
{
	int rc;
	char port[6] = "", error_message[ERROR_MSG_SIZE] = "";

	sprintf(port, "%d", user_param->port);
	hints->ai_family = user_param->ai_family;
	// if we have servername specified, it is a client, we should use server name
	// if it is not specified, we should use explicit source_ip if possible
	if ((NULL != user_param->servername) || (!user_param->has_source_ip)) {
		rc = rdma_getaddrinfo(user_param->servername, port, hints, rai);
	}
	else {
		rc = rdma_getaddrinfo(user_param->source_ip, port, hints, rai);
	}

	if (rc) {
		sprintf(error_message,
			"Failed to get RDMA CM address info - Error: %s",
			gai_strerror(rc));
		goto error;
	}

	return rc;

error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_request_ud_connection_parameters(struct pingpong_context *ctx,
		struct perftest_parameters *user_param,
		struct rdma_conn_param *conn_param)
{
	int rc = SUCCESS, connection_index, needed;
	char error_message[ERROR_MSG_SIZE] = "";
	struct ibv_recv_wr recv_wr, *recv_failure;
	struct ibv_sge sge;
	struct cma_node *cm_node;

	needed = ((user_param->connection_type == UD)
				&& ((user_param->tst == BW && user_param->duplex)
					|| (user_param->tst == LAT)));

	if (!needed) {
		return rc;
	}

	connection_index = ctx->cma_master.connection_index;
	cm_node = &ctx->cma_master.nodes[connection_index];

	recv_wr.next = NULL;
	recv_wr.sg_list = &sge;
	recv_wr.num_sge = 1;
	recv_wr.wr_id = 0;

	sge.length = UD_ADDITION + sizeof(uint32_t);
	sge.lkey = ctx->mr[connection_index]->lkey;
	sge.addr = buf_to_mr_addr(ctx, connection_index, ctx->buf[connection_index]);

	rc = ibv_post_recv(cm_node->cma_id->qp, &recv_wr, &recv_failure);
	if (rc) {
		sprintf(error_message,
			"Failed to post receive for connection %d for RDMA CM UD "
			"request connection parameters.", connection_index);
		goto error;
	}

	conn_param->qp_num = cm_node->cma_id->qp->qp_num;
	return rc;

error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_initialize_ud_connection_parameters(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int rc = SUCCESS, connection_index, needed;
	char error_message[ERROR_MSG_SIZE] = "";
	struct ibv_qp_attr attr;
	struct ibv_qp_init_attr init_attr;
	struct ibv_wc wc;
	struct cma_node *cm_node;
	void* grh_buffer;

	needed = ((user_param->connection_type == UD)
				&& ((user_param->tst == BW && user_param->duplex)
					|| (user_param->tst == LAT)));

	if (!needed) {
		return rc;
	}

	connection_index = ctx->cma_master.connection_index;
	if (comm_poll_cq(ctx->recv_cq, &wc,
			 &ctx->cma_master.connect_deadline, "UD recv"))
		return FAILURE;

	rc = wc.status || !(wc.opcode & IBV_WC_RECV) || wc.wr_id != 0;
	if (rc) {
		sprintf(error_message,
			"Failed to poll CQ.\nBad WQE status when trying to create "
			"AH for UD connection in RDMA CM:\n Status: %d ; ID: %d.",
			(int)wc.status, (int)wc.wr_id);
		goto error;
	}

	cm_node = &ctx->cma_master.nodes[connection_index];
	grh_buffer = ctx->buf[connection_index];

	if (user_param->memory_type != MEMORY_HOST){
		struct pingpong_dest *temp_buffer;
		ALLOCATE(temp_buffer, struct pingpong_dest, sizeof(struct pingpong_dest));
		ctx->memory->copy_buffer_to_host(temp_buffer, ctx->buf[connection_index], sizeof(struct pingpong_dest));
		grh_buffer = temp_buffer;
	}

	ctx->ah[connection_index] = ibv_create_ah_from_wc(ctx->pd, &wc,
		grh_buffer, cm_node->cma_id->port_num);

	if (user_param->memory_type != MEMORY_HOST){
		free(grh_buffer);
	}

	user_param->ah_allocated = 1;
	ibv_query_qp(cm_node->cma_id->qp, &attr, IBV_QP_QKEY, &init_attr);
	//coverity[uninit_use_in_call]
	cm_node->remote_qpn = ntohl(wc.imm_data);
	//coverity[uninit_use]
	cm_node->remote_qkey = attr.qkey;
	return rc;

error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_send_ud_connection_parameters(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, int connection_index)
{
	int rc;
	char error_message[ERROR_MSG_SIZE] = "";
	struct ibv_send_wr send_wr, *bad_send_wr;
	struct ibv_sge sge;
	struct ibv_wc wc;
	struct cma_node *cm_node;

	cm_node = &ctx->cma_master.nodes[connection_index];

	send_wr.next = NULL;
	send_wr.sg_list = &sge;
	send_wr.num_sge = 1;
	send_wr.opcode = IBV_WR_SEND_WITH_IMM;
	send_wr.send_flags = IBV_SEND_SIGNALED;
	send_wr.wr_id = 0;
	send_wr.imm_data = htonl(cm_node->cma_id->qp->qp_num);

	send_wr.wr.ud.ah = ctx->ah[connection_index];
	send_wr.wr.ud.remote_qpn = cm_node->remote_qpn;
	send_wr.wr.ud.remote_qkey = cm_node->remote_qkey;

	sge.length = sizeof(uint32_t);
	sge.lkey = ctx->mr[connection_index]->lkey;
	sge.addr = buf_to_mr_addr(ctx, connection_index, ctx->buf[connection_index]);

	rc = ibv_post_send(cm_node->cma_id->qp, &send_wr, &bad_send_wr);
	if (rc) {
		sprintf(error_message,
			"Failed to post send for connection %d for RDMA CM UD "
			"send connection parameters.", connection_index);
		goto error;
	}

	if (comm_poll_cq(ctx->send_cq, &wc,
			 &ctx->cma_master.connect_deadline, "UD send"))
		return FAILURE;

	//coverity[uninit_use]
	rc = wc.status || wc.opcode != IBV_WC_SEND || wc.wr_id != 0;
	if (rc) {
		sprintf(error_message,
			"Failed to poll CQ.\nBad WQE status when trying to send "
			"UD connection parameters in RDMA CM:\n Status: %d ; ID: %d.",
			(int)wc.status, (int)wc.wr_id);
		goto error;
	}

	return rc;

error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_establish_ud_connection(struct pingpong_context *ctx,
	struct perftest_parameters *user_param, struct rdma_cm_event *event)
{
	int rc = SUCCESS, connection_index, needed;
	char *error_message;
	struct cma_node *cm_node;

	needed = user_param->connection_type == UD;

	if (!needed) {
		return rc;
	}

	connection_index = ctx->cma_master.disconnects_left;
	cm_node = &ctx->cma_master.nodes[connection_index];
	cm_node->remote_qpn = event->param.ud.qp_num;
	cm_node->remote_qkey = event->param.ud.qkey;

	ctx->ah[connection_index] = ibv_create_ah(ctx->pd,
		&event->param.ud.ah_attr);
	if (!ctx->ah[connection_index]) {
		error_message = "Failed to create AH for RDMA CM connection.";
		goto error;
	}
	user_param->ah_allocated = 1;

	if ((user_param->tst == BW && user_param->duplex)
		|| (user_param->tst == LAT)) {
		rc = rdma_cm_send_ud_connection_parameters(ctx, user_param,
			connection_index);
		if (rc) {
			error_message = "Failed to send UD connection parameters "
				"to the remote node.";
			goto error;
		}
	}

	return rc;

error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
void rdma_cm_connect_error(struct pingpong_context *ctx)
{
	ctx->cma_master.connects_left--;
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_address_handler(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, struct rdma_cm_id *cma_id)
{
	int rc;
	char *error_message;

	if (user_param->tos != DEF_TOS) {
		rc = rdma_set_option(cma_id, RDMA_OPTION_ID,
			RDMA_OPTION_ID_TOS, &user_param->tos, sizeof(uint8_t));
		if (rc) {
			error_message = \
				"Failed to set ToS(Type of Service) option for RDMA "
				"CM connection.";
			goto error;
		}
	}

	if (user_param->connection_type == RC) {
		rc = rdma_set_option(cma_id, RDMA_OPTION_ID, RDMA_OPTION_ID_ACK_TIMEOUT,
					&user_param->qp_timeout, sizeof(uint8_t));
		if (rc) {
			error_message = "Failed to set qp_timeout.";
			rdma_cm_connect_error(ctx);
			goto error;
		}
	}

	rc = rdma_resolve_route(cma_id, 2000);
	if (rc) {
		error_message = "Failed to resolve RDMA CM route.";
		rdma_cm_connect_error(ctx);
		goto error;
	}

	return rc;

error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_route_handler(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, struct rdma_cm_id *cma_id)
{
	int i, rc, connection_index = -1;
	char *error_message;
	struct rdma_conn_param conn_param;

	/* find the matching QP index for the given cma_id */
	for (i = 0; i < user_param->num_of_qps; i++) {
		if (ctx->cma_master.nodes[i].cma_id == cma_id) {
			connection_index = i;
			break;
		}
	}
	if (connection_index == -1) {
		error_message = "Failed to find matching CM node.";
		goto error;
	}

	ctx->context = cma_id->verbs;

	// Initialization of client contexts in case of first connection:
	if ((user_param->use_event && !ctx->send_channel)|| !ctx->pd) {
		rc = ctx_init(ctx, user_param);
		if (rc) {
			error_message = "Failed to initialize RDMA contexts.";
			goto error;
		}
	}

	ctx->cm_id = cma_id;

	/* Only create qp when it's not available
	 * (i.e. avoid recreating qp during retry) */
	if(!ctx->qp[connection_index]) {
		rc = create_qp_main(ctx, user_param, connection_index);
		if (rc) {
			error_message = "Failed to create QP.";
			goto error;
		}
	}

	memset(&conn_param, 0, sizeof conn_param);

	if (user_param->verb == READ || user_param->verb == ATOMIC || validation_is_async(user_param->data_validation)) {
		conn_param.responder_resources = user_param->out_reads;
		conn_param.initiator_depth = user_param->out_reads;
	}

	conn_param.retry_count = user_param->retry_count;
	conn_param.rnr_retry_count = user_param->retry_count;
	conn_param.private_data = ctx->cma_master.rai->ai_connect;
	conn_param.private_data_len = ctx->cma_master.rai->ai_connect_len;

	rc = rdma_connect(cma_id, &conn_param);
	if (rc) {
		error_message = "Failed to connect through RDMA CM.";
		/* IB core will destroy cm id if failed.
		 * Set cma_id to NULL to avoid double free.*/
		ctx->cm_id = NULL;
		ctx->cma_master.nodes[connection_index].cma_id = NULL;
		goto error;
	}

	return rc;

error:
	rdma_cm_connect_error(ctx);
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_connection_request_handler(struct pingpong_context *ctx,
				       struct perftest_parameters *user_param,
				       struct rdma_cm_event *event, struct rdma_cm_id *cma_id)
{
	int rc, connection_index;
	char *error_message = "";
	struct cma_node *cm_node;
	struct rdma_conn_param conn_param;
	struct ibv_qp_attr rtr_attr = {
		.min_rnr_timer = MIN_RNR_TIMER,
	};

	connection_index = ctx->cma_master.connection_index;

	if (connection_index == user_param->num_of_qps) {
		goto error_1;
	}

	cm_node = &ctx->cma_master.nodes[connection_index];
	cm_node->cma_id = cma_id;

	ctx->context = cma_id->verbs;
	// Initialization of server contexts in case of first connection:
	if ((user_param->use_event && !ctx->send_channel)|| !ctx->pd) {
		rc = ctx_init(ctx, user_param);
		if (rc) {
			error_message = "Failed to initialize RDMA contexts.";
			goto error_2;
		}
	}

	ctx->cm_id = cm_node->cma_id;

	/* Only create qp when it's not available
	 * (i.e. avoid recreating qp during retry) */
	if(!ctx->qp[connection_index]) {
		rc = create_qp_main(ctx, user_param, connection_index);
		if (rc) {
			error_message = "Failed to create QP.";
			goto error_2;
		}
	}

	memset(&conn_param, 0, sizeof(conn_param));

	if (user_param->verb == READ || user_param->verb == ATOMIC || validation_is_async(user_param->data_validation)) {
		conn_param.responder_resources =
			(user_param->out_reads > event->param.conn.initiator_depth)
			? event->param.conn.initiator_depth : user_param->out_reads;

		conn_param.initiator_depth =
			(user_param->out_reads > event->param.conn.responder_resources)
			? event->param.conn.responder_resources : user_param->out_reads;
	}

	conn_param.retry_count = user_param->retry_count;
	conn_param.rnr_retry_count = user_param->retry_count;

	rc = rdma_cm_request_ud_connection_parameters(ctx, user_param,
		&conn_param);
	if (rc) {
		error_message = \
			"Failed request UD connection parameters for RDMA CM.";
		goto error_2;
	}

	if (user_param->connection_type == RC) {
		rc = rdma_set_option(ctx->cm_id, RDMA_OPTION_ID,
					RDMA_OPTION_ID_ACK_TIMEOUT,
					&user_param->qp_timeout, sizeof(uint8_t));
		if (rc) {
			error_message = "Failed to set qp_timeout.";
			goto error_2;
		}
	}

	rc = rdma_accept(ctx->cm_id, &conn_param);
	if (rc) {
		error_message = "Failed to accept RDMA CM connection.";
		goto error_2;
	}

	if (user_param->connection_type == RC)
	{
		ibv_modify_qp(ctx->qp[connection_index], &rtr_attr, IBV_QP_MIN_RNR_TIMER);
	}

	rc = rdma_cm_initialize_ud_connection_parameters(ctx, user_param);
	if (rc) {
		error_message = \
			"Failed to initialize UD connection parameters for RDMA CM.";
		goto error_2;
	}

	ctx->cma_master.nodes[connection_index].connected = 1;
	ctx->cma_master.connection_index++;
	ctx->cma_master.connects_left--;
	ctx->cma_master.disconnects_left++;
	return rc;

error_2:
	cm_node->cma_id = NULL;
	rdma_cm_connect_error(ctx);

error_1:
	rdma_reject(ctx->cm_id, NULL, 0);
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_connection_established_handler(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, struct rdma_cm_event *event)
{
	int i, rc = SUCCESS;
	char *error_message;

	rc = rdma_cm_establish_ud_connection(ctx, user_param, event);
	if (rc) {
		error_message = "Failed to establish UD connection for RDMA CM.";
		goto error;
	}

	/* Only mark the cm node as connected when ESTABLISHED is reached.
	 * Prevent semi-connected states from escaping the cleanup mechanism.
	 */
	for (i = 0; i < user_param->num_of_qps; i++) {
		if (ctx->cma_master.nodes[i].cma_id == event->id) {
			ctx->cma_master.nodes[i].connected = 1;
			break;
		}
	}

	if (user_param->machine == CLIENT) {
		ctx->cma_master.connects_left--;
		ctx->cma_master.disconnects_left++;
	}

	return rc;

error:
	rdma_cm_connect_error(ctx);
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_event_error_handler(struct pingpong_context *ctx,
		struct rdma_cm_event *event)
{
	char error_message[ERROR_MSG_SIZE] = "";

	sprintf(error_message, "RDMA CM event error:\nEvent: %s; error: %d.\n",
		rdma_event_str(event->event), event->status);
	rdma_cm_connect_error(ctx);
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
void rdma_cm_disconnect_handler(struct pingpong_context *ctx,
				struct rdma_cm_event *event)
{
	if(event->status != 0) {
		fprintf(stderr, "RDMA CM disconnect event received with error status: %d\n", event->status);
	}
	fflush(stderr);
	ctx->cma_master.disconnects_left--;
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_events_dispatcher(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, struct rdma_cm_id *cma_id,
		struct rdma_cm_event *event)
{
	int rc = SUCCESS;

	switch (event->event) {
	case RDMA_CM_EVENT_ADDR_RESOLVED:
		rc = rdma_cm_address_handler(ctx, user_param, cma_id);
		break;
	case RDMA_CM_EVENT_ROUTE_RESOLVED:
		rc = rdma_cm_route_handler(ctx, user_param, cma_id);
		break;
	case RDMA_CM_EVENT_CONNECT_REQUEST:
		rc = rdma_cm_connection_request_handler(ctx, user_param, event, cma_id);
		break;
	case RDMA_CM_EVENT_ESTABLISHED:
		rc = rdma_cm_connection_established_handler(ctx, user_param, event);
		break;
	case RDMA_CM_EVENT_ADDR_ERROR:
	case RDMA_CM_EVENT_ROUTE_ERROR:
	case RDMA_CM_EVENT_CONNECT_ERROR:
	case RDMA_CM_EVENT_UNREACHABLE:
	case RDMA_CM_EVENT_REJECTED:
		rc = rdma_cm_event_error_handler(ctx, event);
		break;
	case RDMA_CM_EVENT_DISCONNECTED:
		rdma_cm_disconnect_handler(ctx, event);
		break;
	case RDMA_CM_EVENT_DEVICE_REMOVAL:
		/* Cleanup will occur after test completes. */
		break;
	default:
		break;
	}

	return rc;
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_connect_events(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int rc = SUCCESS;
	char *error_message;
	struct rdma_cm_event *event;

	while (ctx->cma_master.connects_left) {
		rc = rdma_cm_get_event_timeout(ctx->cma_master.channel, &event,
			&ctx->cma_master.connect_deadline, "connect");
		if (rc) {
			error_message = "Failed to get RDMA CM event.";
			goto error;
		}

		//coverity[uninit_use]
		rc = rdma_cm_events_dispatcher(ctx, user_param, event->id, event);
		if (rc) {
			error_message = "Failed to handle RDMA CM event.";
			goto ack;
		}

		rc = rdma_ack_cm_event(event);
		if (rc) {
			error_message = "Failed to ACK RDMA CM event after handling.";
			goto error;
		}
	}

	return rc;
ack:
	rdma_ack_cm_event(event);
error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_disconnect_nodes(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int rc = SUCCESS, i;
	char *error_message;
	struct rdma_cm_event *event;
	struct comm_deadline deadline;

	if (!ctx->cma_master.disconnects_left
		|| user_param->connection_type == UD)
		return rc;

	if (comm_deadline_init(&deadline, COMM_EXCHANGE_TIMEOUT_SEC))
		return FAILURE;

	for (i = 0; i < user_param->num_of_qps; i++) {
		if (!ctx->cma_master.nodes[i].connected) {
			continue;
		}

		ctx->cma_master.nodes[i].connected = 0;
		if (user_param->machine == SERVER) {
			rc = rdma_disconnect(ctx->cma_master.nodes[i].cma_id);
			if (rc) {
				error_message = "Failed to disconnect RDMA CM connection.";
				goto error;
			}
		}
	}
	while (ctx->cma_master.disconnects_left) {
		rc = rdma_cm_get_event_timeout(ctx->cma_master.channel, &event,
			&deadline, "disconnect");
		if (rc) {
			error_message = "Failed to get RDMA CM event.";
			goto error;
		}
		//coverity[uninit_use]
		rc = rdma_cm_events_dispatcher(ctx, user_param, event->id, event);
		if (rc) {
			error_message = "Failed to handle RDMA CM event.";
			goto ack;
		}
		rc = rdma_ack_cm_event(event);
		if (rc) {
			error_message = "Failed to ACK RDMA CM event after handling.";
			goto error;
		}
	}

	return rc;
ack:
	rdma_ack_cm_event(event);
error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_server_connection(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, struct rdma_addrinfo *hints)
{
	int rc;
	char error_message[ERROR_MSG_SIZE] = "";
	struct rdma_cm_id *listen_id;

	rc = rdma_create_id(ctx->cma_master.channel, &listen_id, &ctx->cma_master,
		hints->ai_port_space);
	if (rc) {
		sprintf(error_message, "Failed to create RDMA CM server control ID.");
		goto error;
	}

	hints->ai_flags |= RAI_PASSIVE;
	rc = rdma_cm_get_rdma_address(user_param, hints, &ctx->cma_master.rai);
	if (rc) {
		sprintf(error_message,
			"Failed to get RDMA CM address - Error: %s.", gai_strerror(rc));
		goto destroy_id;
	}

	rc = rdma_bind_addr(listen_id, ctx->cma_master.rai->ai_src_addr);
	if (rc) {
		sprintf(error_message,
			"Failed to bind RDMA CM address on the server.");
		goto destroy_id;
	}

	rc = rdma_listen(listen_id, user_param->num_of_qps);
	if (rc) {
		sprintf(error_message,
			"Failed to listen on RDMA CM server listen ID.");
		goto destroy_id;
	}

	rc = rdma_cm_connect_events(ctx, user_param);
	if (rc) {
		goto destroy_id;
	}

	rc = rdma_destroy_id(listen_id);
	if (rc) {
		sprintf(error_message, "Failed to destroy RDMA CM server listen ID.");
		goto error;
	}

	return rc;

destroy_id:
	//coverity[uninit_use_in_call]
	rdma_destroy_id(listen_id);

error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int _rdma_cm_client_connection(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, struct rdma_addrinfo *hints)
{
	int i, rc;
	char error_message[ERROR_MSG_SIZE] = "";

	if (!ctx->cma_master.rai) {
		rc = rdma_cm_get_rdma_address(user_param, hints, &ctx->cma_master.rai);
		if (rc) {
			sprintf(error_message,
				"Failed to get RDMA CM address - Error: %s.", gai_strerror(rc));
			goto error;
		}
	}

	for (i = 0; i < user_param->num_of_qps; i++) {
		if (ctx->cma_master.nodes[i].connected) {
			continue;
		}
		rc = rdma_resolve_addr(ctx->cma_master.nodes[i].cma_id,
			ctx->cma_master.rai->ai_src_addr,
			ctx->cma_master.rai->ai_dst_addr, 2000);
		if (rc) {
			sprintf(error_message, "Failed to resolve RDMA CM address for cm node %d.", i);
			rdma_cm_connect_error(ctx);
			goto error;
		}
	}

	rc = rdma_cm_connect_events(ctx, user_param);
	if (rc) {
		sprintf(error_message, "Failed to connect RDMA CM events.");
		goto error;
	}

	return rc;

error:
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_client_connection(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, struct rdma_addrinfo *hints)
{
	int i, rc, max_retries = 10, delay = 100000;
	char error_message[ERROR_MSG_SIZE] = "";
	struct comm_deadline *deadline = &ctx->cma_master.connect_deadline;

	for (i = 0; i < max_retries; i++) {
		if (comm_deadline_remaining_ms(deadline) <= 0)
			break;
		if (i > 0) {
			rc = rdma_cm_allocate_nodes(ctx, user_param, hints, true);
			if (rc) {
				sprintf(error_message,
					"Failed to reallocate RDMA CM nodes during retry.");
				goto error;
			}
		}
		rc = _rdma_cm_client_connection(ctx, user_param, hints);
		if (!rc) {
			return rc;
		}

		rc = rdma_cm_destroy_cma(ctx, user_param);
		if (rc) {
			sprintf(error_message, "Failed to destroy RDMA CM contexts.");
			goto error;
		}
		if (i + 1 < max_retries &&
		    comm_deadline_remaining_ms(deadline) > delay / 1000)
			usleep(delay);
	}

	sprintf(error_message,
		"Failed to connect RDMA CM client after %d attempts.", i);

error:
	return error_handler(error_message);
}

/******************************************************************************
 * Convert a sockaddr (IPv4 or IPv6) to a 16-byte GID suitable for
 * comparison against the device's GID table.  Returns 0 on success.
 ******************************************************************************/
static int sockaddr_to_gid(const struct sockaddr *addr, union ibv_gid *gid)
{
	memset(gid, 0, sizeof(*gid));

	if (addr->sa_family == AF_INET) {
		const struct sockaddr_in *s4 = (const struct sockaddr_in *)addr;
		gid->raw[10] = 0xff;
		gid->raw[11] = 0xff;
		memcpy(&gid->raw[12], &s4->sin_addr, 4);
		return 0;
	}

	if (addr->sa_family == AF_INET6) {
		const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)addr;
		memcpy(gid->raw, &s6->sin6_addr, 16);
		return 0;
	}

	return -1;
}

/******************************************************************************
 * Scan the GID table on the given device/port and return the index whose
 * entry matches 'target'.  Returns the index (>= 0) or -1 if not found.
 ******************************************************************************/
static int find_gid_index(struct ibv_context *context, uint8_t port,
			  const union ibv_gid *target)
{
	struct ibv_port_attr port_attr;
	union ibv_gid entry;
	int i;

	if (ibv_query_port(context, port, &port_attr))
		return -1;

	for (i = 0; i < port_attr.gid_tbl_len; i++) {
		if (ibv_query_gid(context, port, i, &entry))
			continue;
		if (!memcmp(entry.raw, target->raw, sizeof(entry.raw)))
			return i;
	}

	return -1;
}

/******************************************************************************
 * After rdma_cm connection is established, the actual device, port, and GID
 * may differ from what the user requested via --ib-dev / -x.  Refresh
 * user_param so that subsequent header prints reflect reality.
 ******************************************************************************/
static void update_rdma_cm_params(struct pingpong_context *ctx,
				  struct perftest_parameters *user_param,
				  struct perftest_comm *comm)
{
	struct rdma_cm_id *cm_id;
	struct sockaddr *src_addr;
	union ibv_gid src_gid;
	int idx;

	cm_id = ctx->cma_master.nodes[0].cma_id;
	if (!cm_id || !cm_id->verbs)
		return;

	free(user_param->ib_devname);
	user_param->ib_devname = strdup(ibv_get_device_name(cm_id->verbs->device));

	/* Similarly, the physical port may differ from what the user assumed. */
	user_param->ib_port = cm_id->port_num;

	/* Find the GID index that matches the source address rdma_cm actually
	 * used: convert the resolved local sockaddr to a GID, then look it up
	 * in the device's GID table. */
	src_addr = rdma_get_local_addr(cm_id);
	if (!src_addr)
		return;

	if (sockaddr_to_gid(src_addr, &src_gid))
		return;

	idx = find_gid_index(ctx->context, user_param->ib_port, &src_gid);
	if (idx >= 0) {
		user_param->gid_index = idx;
		user_param->use_gid_user = 1;
		/* comm->rdma_params is a separate copy used by
		 * ctx_print_pingpong_data() — keep it in sync. */
		if (comm && comm->rdma_params)
			comm->rdma_params->gid_index = idx;
	}
}

/******************************************************************************
*
******************************************************************************/
int create_rdma_cm_connection(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, struct perftest_comm *comm,
		struct pingpong_dest *my_dest, struct pingpong_dest *rem_dest)
{
	int i;
	int rc;
	char *error_message;
	struct rdma_addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	ctx->cma_master.connects_left = user_param->num_of_qps;

	ctx->cma_master.channel = rdma_create_event_channel();
	if (!ctx->cma_master.channel) {
		error_message = "Failed to create RDMA CM event channel.";
		goto error;
	}

	rc = rdma_cm_allocate_nodes(ctx, user_param, &hints, false);
	if (rc) {
		error_message = "Failed to allocate RDMA CM nodes.";
		goto destroy_rdma_id;
	}

	rc = ctx_hand_shake(comm, &my_dest[0], &rem_dest[0]);
	if (rc) {
		error_message = "Failed to sync between client and server "
			"before creating RDMA CM connection.";
		goto destroy_rdma_id;
	}

	if (comm_deadline_init(&ctx->cma_master.connect_deadline,
			       COMM_EXCHANGE_TIMEOUT_SEC)) {
		error_message = "Failed to start CM connection timer.";
		goto destroy_rdma_id;
	}
	if (user_param->machine == CLIENT) {
		rc = rdma_cm_client_connection(ctx, user_param, &hints);
	} else {
		rc = rdma_cm_server_connection(ctx, user_param, &hints);
	}

	if (rc) {
		error_message = "Failed to create RDMA CM connection.";
		goto destroy_rdma_id;
	}

	rc = ctx_hand_shake(comm, &my_dest[0], &rem_dest[0]);
	if (rc) {
		error_message = "Failed to sync between client and server "
			"after creating RDMA CM connection.";
		goto destroy_rdma_id;
	}

	free(hints.ai_src_addr);

	update_rdma_cm_params(ctx, user_param, comm);

	return rc;


destroy_rdma_id:
	if (user_param->machine == CLIENT) {
		for (i = 0; i < user_param->num_of_qps; i++) {
			struct cma_node * cm_node = &ctx->cma_master.nodes[i];
			if(cm_node && cm_node->cma_id)
			{
				rc = rdma_destroy_id(cm_node->cma_id);
				if (rc) {
					sprintf(error_message,
						"Failed to destroy RDMA CM ID number %d.",
						i);
					goto error;
				}
				cm_node->cma_id = NULL;
			}
		}
	}
	free(hints.ai_src_addr);
	rdma_cm_destroy_master(ctx);

error:
	return error_handler(error_message);
}


/******************************************************************************
 * End
 ******************************************************************************/
