/*
 * Copyright (c) 2026 Resnics. All rights reserved.
 *
 * QP histogram runtime.  This interface intentionally does not expose
 * libibverbs or perftest resource types.
 */

#ifndef QP_HISTOGRAM_H
#define QP_HISTOGRAM_H

#include <stdint.h>

enum qp_hist_direction {
	QP_HIST_TX = 1,
	QP_HIST_RX = 2,
};

enum qp_hist_abort_reason {
	QP_HIST_ABORT_UNKNOWN_SRQ_QPN = 1,
};

struct qp_hist_abort_info {
	enum qp_hist_abort_reason reason;
	uint32_t cqe_qpn;
	uint32_t wc_opcode;
	uint32_t wc_status;
	uint64_t wr_id;
	uint32_t local_qp_count;
	const char *wc_status_name;
};

struct qp_hist_config {
	int enabled;
	unsigned int interval_ms;
	int reporter_cpu;
	int full_output;
	int report_gbits;
	uint32_t worker_id;
	uint64_t message_size;
	const char *output_file;
};

struct qp_hist_qp_meta {
	uint32_t global_qp_id;
	uint32_t local_qp_index;
	uint32_t hardware_qpn;
	uint16_t port_id;
};

struct qp_hist_runtime;

int qp_hist_create(struct qp_hist_runtime **runtime,
		   const struct qp_hist_config *config,
		   const struct qp_hist_qp_meta *qp_meta,
		   uint32_t qp_count, uint32_t direction_mask,
		   uint32_t cq_mod);
int qp_hist_sample_start(struct qp_hist_runtime *runtime, uint64_t start_ns);
void qp_hist_add(struct qp_hist_runtime *runtime,
		 enum qp_hist_direction direction,
		 uint32_t qp_index, uint64_t completed_ops);
int qp_hist_qp_index_by_qpn(const struct qp_hist_runtime *runtime,
			    uint32_t hardware_qpn);
void qp_hist_abort(struct qp_hist_runtime *runtime,
		   const struct qp_hist_abort_info *info);
void qp_hist_maybe_rotate(struct qp_hist_runtime *runtime);
void qp_hist_sample_stop(struct qp_hist_runtime *runtime, uint64_t stop_ns);
void qp_hist_destroy(struct qp_hist_runtime **runtime);
int qp_hist_is_started(const struct qp_hist_runtime *runtime);

uint64_t qp_hist_monotonic_ns(void);

#endif
