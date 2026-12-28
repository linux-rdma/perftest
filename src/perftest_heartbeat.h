/*
 * Copyright (c) 2026 Resnics Technology.  All rights reserved.
 *
 * This software is available under the same licenses as perftest.
 */
#ifndef PERFTEST_HEARTBEAT_H
#define PERFTEST_HEARTBEAT_H

#include <stddef.h>
#include <stdint.h>

#define PROGRESS_HEARTBEAT_MAGIC UINT32_C(0x50484254)
#define PROGRESS_HEARTBEAT_VERSION 1
#define PROGRESS_HEARTBEAT_BOUNDARY_BATCH 1024
#define PROGRESS_HEARTBEAT_DATA_ACTIVE UINT32_C(1)

enum progress_heartbeat_type {
	PROGRESS_HEARTBEAT_PROGRESS = 1,
	PROGRESS_HEARTBEAT_DONE,
	PROGRESS_HEARTBEAT_DONE_ACK,
	PROGRESS_HEARTBEAT_ABORT,
};

struct progress_heartbeat_record {
	uint32_t magic;
	uint16_t version;
	uint16_t type;
	uint32_t phase_id;
	uint32_t flags;
	uint64_t progress;
	int32_t status;
	uint32_t reserved;
} __attribute__((packed));

struct perftest_comm;
struct perftest_parameters;
struct pingpong_context;

struct progress_heartbeat {
	struct perftest_comm *comm;
	struct pingpong_context *data_ctx;
	uint64_t progress;
	uint64_t peer_progress;
	uint64_t peer_progress_time;
	uint64_t peer_message_time;
	uint64_t phase_start_time;
	uint64_t next_send_time;
	uint64_t tx_start_time;
	uint32_t phase_id;
	uint32_t boundary_count;
	unsigned int timeout;
	unsigned int interval;
	size_t rx_offset;
	size_t tx_offset;
	size_t rdma_tx_offset;
	struct progress_heartbeat_record rx_record;
	struct progress_heartbeat_record tx_record;
	int enabled;
	int data_active;
	int peer_data_active;
	int peer_expected_data_active;
	int peer_expected;
	int peer_seen;
	int peer_done;
	int done_ack;
	int done_sent;
	int ack_sent;
	int aborted;
	int abort_status;
	int tx_pending;
};

void progress_heartbeat_state_init(struct progress_heartbeat *heartbeat,
		unsigned int timeout);
int progress_heartbeat_boundary_due(struct progress_heartbeat *heartbeat);
int progress_heartbeat_accept(struct progress_heartbeat *heartbeat,
		const struct progress_heartbeat_record *record, uint64_t now);
int progress_heartbeat_peer_stale(struct progress_heartbeat *heartbeat,
		uint64_t now);
void progress_heartbeat_encode(struct progress_heartbeat_record *wire,
		const struct progress_heartbeat_record *record);
void progress_heartbeat_decode(struct progress_heartbeat_record *record,
		const struct progress_heartbeat_record *wire);
int negotiate_heartbeat(struct perftest_comm *comm,
		struct perftest_parameters *user_param);
int progress_heartbeat_start(struct perftest_comm *comm,
		struct pingpong_context *ctx, uint32_t phase_id,
		int data_active);
void add_progress(struct pingpong_context *ctx,
		uint64_t completions);
int progress_heartbeat_maybe_tick(struct pingpong_context *ctx);
int progress_heartbeat_finish(struct perftest_comm *comm);
int progress_heartbeat_wait(struct perftest_comm *comm);
int progress_heartbeat_abort(struct perftest_comm *comm, int status);

#endif
