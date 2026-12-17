/*
 * Copyright (c) 2026 Resnics Technology.  All rights reserved.
 *
 * This software is available under the same licenses as perftest.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "perftest_communication.h"
#include "perftest_heartbeat.h"
#include "perftest_parameters.h"

#define PROGRESS_HEARTBEAT_WRID UINT64_C(0x50484254)
#define PROGRESS_HEARTBEAT_RDMA_ALIGNMENT 64

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

struct progress_heartbeat_config {
	uint32_t magic;
	uint32_t version;
	uint32_t timeout;
};

_Static_assert(sizeof(struct progress_heartbeat_record) == 32,
		"unexpected heartbeat record size");
_Static_assert(sizeof(struct progress_heartbeat_record) <=
	       sizeof(struct pingpong_dest),
	       "heartbeat record exceeds communication receive buffer");

static uint64_t progress_heartbeat_hton64(uint64_t value)
{
	uint32_t high;
	uint32_t low;

	if (htonl(1) == 1)
		return value;
	high = htonl((uint32_t)(value >> 32));
	low = htonl((uint32_t)value);
	return ((uint64_t)low << 32) | high;
}

static uint64_t progress_heartbeat_ntoh64(uint64_t value)
{
	uint32_t high;
	uint32_t low;

	if (ntohl(1) == 1)
		return value;
	high = ntohl((uint32_t)value);
	low = ntohl((uint32_t)(value >> 32));
	return ((uint64_t)high << 32) | low;
}

void progress_heartbeat_state_init(struct progress_heartbeat *heartbeat,
		unsigned int timeout)
{
	memset(heartbeat, 0, sizeof(*heartbeat));
	heartbeat->timeout = timeout;
	heartbeat->peer_expected_data_active = -1;
	heartbeat->interval = timeout / 3;
	if (heartbeat->interval < 1)
		heartbeat->interval = 1;
	if (heartbeat->interval > 5)
		heartbeat->interval = 5;
}

int progress_heartbeat_boundary_due(struct progress_heartbeat *heartbeat)
{
	heartbeat->boundary_count++;
	if (heartbeat->boundary_count <
	    PROGRESS_HEARTBEAT_BOUNDARY_BATCH)
		return 0;

	heartbeat->boundary_count = 0;
	return 1;
}

int progress_heartbeat_accept(struct progress_heartbeat *heartbeat,
		const struct progress_heartbeat_record *record, uint64_t now)
{
	int peer_seen = heartbeat->peer_seen;

	if (record->magic != PROGRESS_HEARTBEAT_MAGIC ||
	    record->version != PROGRESS_HEARTBEAT_VERSION ||
	    record->phase_id != heartbeat->phase_id)
		return -1;
	if (heartbeat->peer_done &&
	    record->type == PROGRESS_HEARTBEAT_PROGRESS)
		return -1;

	switch (record->type) {
	case PROGRESS_HEARTBEAT_PROGRESS:
		heartbeat->peer_data_active =
			!!(record->flags & PROGRESS_HEARTBEAT_DATA_ACTIVE);
		if (heartbeat->peer_expected_data_active >= 0 &&
		    heartbeat->peer_data_active !=
		    heartbeat->peer_expected_data_active)
			return -1;
		if (peer_seen && record->progress < heartbeat->peer_progress)
			return -1;
		if (!peer_seen ||
		    record->progress != heartbeat->peer_progress) {
			heartbeat->peer_progress = record->progress;
			heartbeat->peer_progress_time = now;
		}
		break;
	case PROGRESS_HEARTBEAT_DONE:
		heartbeat->peer_done = 1;
		break;
	case PROGRESS_HEARTBEAT_DONE_ACK:
		heartbeat->done_ack = 1;
		break;
	case PROGRESS_HEARTBEAT_ABORT:
		heartbeat->aborted = 1;
		heartbeat->abort_status = record->status;
		break;
	default:
		return -1;
	}
	heartbeat->peer_seen = 1;
	heartbeat->peer_message_time = now;

	return 0;
}

int progress_heartbeat_peer_stale(struct progress_heartbeat *heartbeat,
		uint64_t now)
{
	uint64_t limit;

	if (heartbeat->peer_done)
		return 0;
	if (!heartbeat->peer_seen) {
		if (!heartbeat->peer_expected)
			return 0;
		limit = heartbeat->timeout + 2ULL * heartbeat->interval;
		return now > heartbeat->phase_start_time + limit;
	}
	limit = heartbeat->timeout + 2ULL * heartbeat->interval;
	if (heartbeat->peer_data_active)
		return now > heartbeat->peer_progress_time + limit;
	return now > heartbeat->peer_message_time + limit;
}

void progress_heartbeat_encode(struct progress_heartbeat_record *wire,
		const struct progress_heartbeat_record *record)
{
	memset(wire, 0, sizeof(*wire));
	wire->magic = htonl(record->magic);
	wire->version = htons(record->version);
	wire->type = htons(record->type);
	wire->phase_id = htonl(record->phase_id);
	wire->flags = htonl(record->flags);
	wire->progress = progress_heartbeat_hton64(record->progress);
	wire->status = (int32_t)htonl((uint32_t)record->status);
	wire->reserved = htonl(record->reserved);
}

void progress_heartbeat_decode(struct progress_heartbeat_record *record,
		const struct progress_heartbeat_record *wire)
{
	memset(record, 0, sizeof(*record));
	record->magic = ntohl(wire->magic);
	record->version = ntohs(wire->version);
	record->type = ntohs(wire->type);
	record->phase_id = ntohl(wire->phase_id);
	record->flags = ntohl(wire->flags);
	record->progress = progress_heartbeat_ntoh64(wire->progress);
	record->status = (int32_t)ntohl((uint32_t)wire->status);
	record->reserved = ntohl(wire->reserved);
}

static uint64_t progress_heartbeat_now(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now))
		return 0;
	return now.tv_sec;
}

static int progress_heartbeat_uses_rdma(struct progress_heartbeat *heartbeat)
{
	return heartbeat->comm->rdma_params->use_rdma_cm ||
		heartbeat->comm->rdma_params->work_rdma_cm;
}

static int progress_heartbeat_post_recv(struct progress_heartbeat *heartbeat)
{
	struct pingpong_context *ctx = heartbeat->comm->rdma_ctx;
	struct ibv_recv_wr wr;
	struct ibv_recv_wr *bad_wr;
	struct ibv_sge list;

	memset(&wr, 0, sizeof(wr));
	list.addr = (uintptr_t)ctx->buf[0];
	list.length = sizeof(struct pingpong_dest);
	list.lkey = ctx->mr[0]->lkey;
	wr.wr_id = SYNC_SPEC_ID;
	wr.sg_list = &list;
	wr.num_sge = 1;
	return ibv_post_recv(ctx->qp[0], &wr, &bad_wr) ? -1 : 0;
}

static int progress_heartbeat_flush_rdma(
		struct progress_heartbeat *heartbeat)
{
	struct pingpong_context *ctx = heartbeat->comm->rdma_ctx;
	struct ibv_wc wc;
	int ne;

	if (!heartbeat->tx_pending)
		return 0;

	ne = ibv_poll_cq(ctx->send_cq, 1, &wc);
	if (ne < 0) {
		fprintf(stderr, "Progress heartbeat send CQ poll failed\n");
		return -1;
	}
	if (!ne)
		return 0;
	if (wc.status || wc.opcode != IBV_WC_SEND ||
	    wc.wr_id != PROGRESS_HEARTBEAT_WRID) {
		fprintf(stderr, "Bad progress heartbeat send completion: "
			"status %d opcode %d wr_id %llu\n", wc.status,
			wc.opcode, (unsigned long long)wc.wr_id);
		return -1;
	}

	heartbeat->tx_pending = 0;
	return 0;
}

static int progress_heartbeat_flush_socket(
		struct progress_heartbeat *heartbeat)
{
	char *data = (char *)&heartbeat->tx_record;
	ssize_t written;

	if (!heartbeat->tx_pending)
		return 0;

	written = send(heartbeat->comm->rdma_params->sockfd,
			data + heartbeat->tx_offset,
			sizeof(heartbeat->tx_record) - heartbeat->tx_offset,
			MSG_DONTWAIT | MSG_NOSIGNAL);
	if (written < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return 0;
		fprintf(stderr, "Progress heartbeat socket send failed: %s\n",
			strerror(errno));
		return -1;
	}

	heartbeat->tx_offset += written;
	if (heartbeat->tx_offset == sizeof(heartbeat->tx_record)) {
		heartbeat->tx_offset = 0;
		heartbeat->tx_pending = 0;
	}
	return 0;
}

static int progress_heartbeat_flush(struct progress_heartbeat *heartbeat)
{
	int ret;

	if (progress_heartbeat_uses_rdma(heartbeat))
		ret = progress_heartbeat_flush_rdma(heartbeat);
	else
		ret = progress_heartbeat_flush_socket(heartbeat);
	if (ret || !heartbeat->tx_pending)
		return ret;
	if (progress_heartbeat_now() <=
	    heartbeat->tx_start_time + heartbeat->timeout)
		return 0;
	fprintf(stderr, "Progress heartbeat send timed out in phase %u\n",
		heartbeat->phase_id);
	return -1;
}

static int progress_heartbeat_send(struct progress_heartbeat *heartbeat,
		enum progress_heartbeat_type type, int status)
{
	struct progress_heartbeat_record record;
	struct pingpong_context *ctx;
	struct ibv_send_wr wr;
	struct ibv_send_wr *bad_wr;
	struct ibv_sge list;
	void *buffer;

	if (progress_heartbeat_flush(heartbeat))
		return -1;
	if (heartbeat->tx_pending)
		return 1;

	memset(&record, 0, sizeof(record));
	record.magic = PROGRESS_HEARTBEAT_MAGIC;
	record.version = PROGRESS_HEARTBEAT_VERSION;
	record.type = type;
	record.phase_id = heartbeat->phase_id;
	if (heartbeat->data_active)
		record.flags = PROGRESS_HEARTBEAT_DATA_ACTIVE;
	record.progress = heartbeat->progress;
	record.status = status;
	progress_heartbeat_encode(&heartbeat->tx_record, &record);

	if (!progress_heartbeat_uses_rdma(heartbeat)) {
		heartbeat->tx_pending = 1;
		heartbeat->tx_start_time = progress_heartbeat_now();
		return progress_heartbeat_flush_socket(heartbeat);
	}

	ctx = heartbeat->comm->rdma_ctx;
	buffer = (char *)ctx->buf[0] + heartbeat->rdma_tx_offset;
	memcpy(buffer, &heartbeat->tx_record,
	       sizeof(heartbeat->tx_record));
	memset(&wr, 0, sizeof(wr));
	list.addr = (uintptr_t)buffer;
	list.length = sizeof(heartbeat->tx_record);
	list.lkey = ctx->mr[0]->lkey;
	wr.wr_id = PROGRESS_HEARTBEAT_WRID;
	wr.sg_list = &list;
	wr.num_sge = 1;
	wr.opcode = IBV_WR_SEND;
	wr.send_flags = IBV_SEND_SIGNALED;
	if (ibv_post_send(ctx->qp[0], &wr, &bad_wr)) {
		fprintf(stderr, "Failed to post progress heartbeat send\n");
		return -1;
	}
	heartbeat->tx_pending = 1;
	heartbeat->tx_start_time = progress_heartbeat_now();
	return 0;
}

static int progress_heartbeat_handle_wire(
		struct progress_heartbeat *heartbeat,
		const struct progress_heartbeat_record *wire, uint64_t now)
{
	struct progress_heartbeat_record record;

	progress_heartbeat_decode(&record, wire);
	if (record.magic != PROGRESS_HEARTBEAT_MAGIC ||
	    record.version != PROGRESS_HEARTBEAT_VERSION ||
	    record.phase_id != heartbeat->phase_id) {
		fprintf(stderr, "Malformed progress heartbeat record: magic "
			"%x version %u phase %u, expected phase %u\n",
			record.magic, record.version, record.phase_id,
			heartbeat->phase_id);
		return -1;
	}
	if (progress_heartbeat_accept(heartbeat, &record, now)) {
		fprintf(stderr, "Invalid progress heartbeat transition: type "
			"%u phase %u progress %llu\n", record.type,
			record.phase_id, (unsigned long long)record.progress);
		return -1;
	}
	return 0;
}

static int progress_heartbeat_receive_socket(
		struct progress_heartbeat *heartbeat, uint64_t now)
{
	char *data = (char *)&heartbeat->rx_record;
	ssize_t received;

	for (;;) {
		received = recv(heartbeat->comm->rdma_params->sockfd,
				data + heartbeat->rx_offset,
				sizeof(heartbeat->rx_record) -
				heartbeat->rx_offset, MSG_DONTWAIT);
		if (received < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return 0;
			if (errno == EINTR)
				continue;
			fprintf(stderr,
				"Progress heartbeat socket receive failed: "
				"%s\n", strerror(errno));
			return -1;
		}
		if (!received) {
			fprintf(stderr,
				"Progress heartbeat peer closed socket\n");
			return -1;
		}
		heartbeat->rx_offset += received;
		if (heartbeat->rx_offset < sizeof(heartbeat->rx_record))
			continue;
		heartbeat->rx_offset = 0;
		if (progress_heartbeat_handle_wire(heartbeat,
				&heartbeat->rx_record, now))
			return -1;
		/* Leave any following legacy-protocol bytes for their owner. */
		return 0;
	}
}

static int progress_heartbeat_receive_rdma(
		struct progress_heartbeat *heartbeat, uint64_t now)
{
	struct pingpong_context *ctx = heartbeat->comm->rdma_ctx;
	struct progress_heartbeat_record wire;
	struct ibv_wc wc;
	int ne;

	ne = ibv_poll_cq(ctx->recv_cq, 1, &wc);
	if (ne < 0) {
		fprintf(stderr, "Progress heartbeat receive CQ poll failed\n");
		return -1;
	}
	if (!ne)
		return 0;
	if (wc.status || !(wc.opcode & IBV_WC_RECV) ||
	    wc.wr_id != SYNC_SPEC_ID) {
		fprintf(stderr, "Bad progress heartbeat receive completion: "
			"status %d opcode %d wr_id %llu\n", wc.status,
			wc.opcode, (unsigned long long)wc.wr_id);
		return -1;
	}
	memcpy(&wire, ctx->buf[0], sizeof(wire));
	if (progress_heartbeat_post_recv(heartbeat)) {
		fprintf(stderr,
			"Failed to repost progress heartbeat receive\n");
		return -1;
	}
	if (progress_heartbeat_handle_wire(heartbeat, &wire, now))
		return -1;
	/* A following CQE may belong to the legacy protocol after DONE. */
	return 0;
}

static int progress_heartbeat_receive(struct progress_heartbeat *heartbeat,
		uint64_t now)
{
	if (progress_heartbeat_uses_rdma(heartbeat))
		return progress_heartbeat_receive_rdma(heartbeat, now);
	return progress_heartbeat_receive_socket(heartbeat, now);
}

static int progress_heartbeat_tick(struct progress_heartbeat *heartbeat)
{
	uint64_t now = progress_heartbeat_now();
	int ret;

	if (progress_heartbeat_flush(heartbeat) ||
	    progress_heartbeat_receive(heartbeat, now))
		return -1;
	if (heartbeat->aborted) {
		fprintf(stderr, "Peer aborted progress heartbeat phase %u "
			"with status %d\n", heartbeat->phase_id,
			heartbeat->abort_status);
		return -1;
	}
	if (heartbeat->peer_done && !heartbeat->ack_sent) {
		ret = progress_heartbeat_send(heartbeat,
				PROGRESS_HEARTBEAT_DONE_ACK, 0);
		if (ret < 0)
			return -1;
		if (!ret)
			heartbeat->ack_sent = 1;
	}
	if (progress_heartbeat_peer_stale(heartbeat, now)) {
		if (heartbeat->peer_seen && !heartbeat->peer_data_active)
			fprintf(stderr,
				"Peer sent no control message in progress "
				"heartbeat phase %u\n", heartbeat->phase_id);
		else
			fprintf(stderr, "Peer made no data completion progress "
				"in phase %u; last count %llu\n",
				heartbeat->phase_id,
				(unsigned long long)heartbeat->peer_progress);
		progress_heartbeat_send(heartbeat,
				PROGRESS_HEARTBEAT_ABORT, ETIMEDOUT);
		return -1;
	}
	if (!heartbeat->peer_done && !heartbeat->done_sent &&
	    now >= heartbeat->next_send_time) {
		ret = progress_heartbeat_send(heartbeat,
				PROGRESS_HEARTBEAT_PROGRESS, 0);
		if (ret < 0)
			return -1;
		if (!ret)
			heartbeat->next_send_time = now + heartbeat->interval;
	}
	return 0;
}

int negotiate_heartbeat(struct perftest_comm *comm,
		struct perftest_parameters *user_param)
{
	struct progress_heartbeat_config local, remote;
	struct progress_heartbeat *heartbeat = &comm->heartbeat;

	progress_heartbeat_state_init(heartbeat,
			user_param->progress_timeout);
	heartbeat->comm = comm;
	if (!user_param->progress_heartbeat)
		return 0;

	local.magic = htonl(PROGRESS_HEARTBEAT_MAGIC);
	local.version = htonl(PROGRESS_HEARTBEAT_VERSION);
	local.timeout = htonl(user_param->progress_timeout);
	memset(&remote, 0, sizeof(remote));
	if (ctx_xchg_data(comm, &local, &remote, sizeof(local)))
		return -1;
	if (ntohl(remote.magic) != PROGRESS_HEARTBEAT_MAGIC ||
	    ntohl(remote.version) != PROGRESS_HEARTBEAT_VERSION)
		return -1;
	if (ntohl(remote.timeout) != user_param->progress_timeout) {
		fprintf(stderr, "Progress heartbeat timeout mismatch: local "
			"%u, remote %u\n", user_param->progress_timeout,
			ntohl(remote.timeout));
		return -1;
	}

	heartbeat->enabled = 1;
	heartbeat->rdma_tx_offset =
		(sizeof(struct pingpong_dest) +
		 PROGRESS_HEARTBEAT_RDMA_ALIGNMENT - 1) &
		~(PROGRESS_HEARTBEAT_RDMA_ALIGNMENT - 1);
	if (progress_heartbeat_uses_rdma(heartbeat) &&
	    heartbeat->rdma_tx_offset + sizeof(heartbeat->tx_record) >
	    comm->rdma_ctx->buff_size) {
		fprintf(stderr,
			"Communication buffer is too small for progress "
			"heartbeat\n");
		return -1;
	}
	return 0;
}

int progress_heartbeat_start(struct perftest_comm *comm,
		struct pingpong_context *ctx, uint32_t phase_id,
		int data_active)
{
	struct progress_heartbeat *heartbeat = &comm->heartbeat;

	if (!heartbeat->enabled)
		return 0;
	heartbeat->data_ctx = ctx;
	heartbeat->progress = 0;
	heartbeat->peer_progress = 0;
	heartbeat->peer_progress_time = 0;
	heartbeat->peer_message_time = 0;
	heartbeat->phase_start_time = progress_heartbeat_now();
	heartbeat->next_send_time = 0;
	heartbeat->phase_id = phase_id;
	heartbeat->boundary_count = 0;
	heartbeat->rx_offset = 0;
	heartbeat->tx_offset = 0;
	heartbeat->data_active = data_active;
	heartbeat->peer_data_active = 0;
	heartbeat->peer_expected_data_active =
		comm->rdma_params->duplex || !data_active;
	heartbeat->peer_expected = 1;
	heartbeat->peer_seen = 0;
	heartbeat->peer_done = 0;
	heartbeat->done_ack = 0;
	heartbeat->done_sent = 0;
	heartbeat->ack_sent = 0;
	heartbeat->aborted = 0;
	heartbeat->abort_status = 0;
	heartbeat->tx_pending = 0;
	ctx->heartbeat = heartbeat;
	return progress_heartbeat_tick(heartbeat);
}

void add_progress(struct pingpong_context *ctx,
		uint64_t completions)
{
	if (ctx->heartbeat && ctx->heartbeat->enabled)
		ctx->heartbeat->progress += completions;
}

int progress_heartbeat_maybe_tick(struct pingpong_context *ctx)
{
	if (!ctx->heartbeat || !ctx->heartbeat->enabled)
		return 0;
	if (!progress_heartbeat_boundary_due(ctx->heartbeat))
		return 0;
	return progress_heartbeat_tick(ctx->heartbeat);
}

static void progress_heartbeat_stop(struct progress_heartbeat *heartbeat)
{
	if (heartbeat->data_ctx)
		heartbeat->data_ctx->heartbeat = NULL;
	heartbeat->data_ctx = NULL;
}

int progress_heartbeat_finish(struct perftest_comm *comm)
{
	struct progress_heartbeat *heartbeat = &comm->heartbeat;
	uint64_t deadline;
	int ret;

	if (!heartbeat->enabled)
		return 0;
	deadline = progress_heartbeat_now() + heartbeat->timeout;
	while (progress_heartbeat_now() <= deadline) {
		if (heartbeat->done_ack &&
		    (!heartbeat->peer_data_active || heartbeat->peer_done) &&
		    (!heartbeat->peer_done || heartbeat->ack_sent)) {
			if (progress_heartbeat_flush(heartbeat))
				goto fail;
			if (!heartbeat->tx_pending) {
				progress_heartbeat_stop(heartbeat);
				return 0;
			}
			usleep(2000);
			continue;
		}
		if (!heartbeat->done_sent) {
			ret = progress_heartbeat_send(heartbeat,
					PROGRESS_HEARTBEAT_DONE, 0);
			if (ret < 0)
				goto fail;
			if (!ret)
				heartbeat->done_sent = 1;
		}
		if (progress_heartbeat_tick(heartbeat))
			goto fail;
		usleep(2000);
	}
	fprintf(stderr, "Timed out finishing progress heartbeat phase\n");
fail:
	progress_heartbeat_send(heartbeat, PROGRESS_HEARTBEAT_ABORT,
			ETIMEDOUT);
	progress_heartbeat_stop(heartbeat);
	return -1;
}

int progress_heartbeat_wait(struct perftest_comm *comm)
{
	struct progress_heartbeat *heartbeat = &comm->heartbeat;

	if (!heartbeat->enabled)
		return 0;
	for (;;) {
		if (heartbeat->peer_done && heartbeat->ack_sent) {
			if (progress_heartbeat_flush(heartbeat))
				goto fail;
			if (!heartbeat->tx_pending) {
				progress_heartbeat_stop(heartbeat);
				return 0;
			}
			usleep(2000);
			continue;
		}
		if (progress_heartbeat_tick(heartbeat))
			goto fail;
		usleep(2000);
	}
fail:
	progress_heartbeat_stop(heartbeat);
	return -1;
}

int progress_heartbeat_abort(struct perftest_comm *comm, int status)
{
	struct progress_heartbeat *heartbeat = &comm->heartbeat;
	int ret;

	if (!heartbeat->enabled)
		return 0;
	ret = progress_heartbeat_send(heartbeat, PROGRESS_HEARTBEAT_ABORT,
			status);
	progress_heartbeat_stop(heartbeat);
	return ret < 0 ? -1 : 0;
}
