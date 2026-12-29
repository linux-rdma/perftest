#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "qp_histogram.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <stdio_ext.h>
#endif

#define QP_HIST_BUFFER_COUNT 3
#define QP_HIST_FULL_THRESHOLD 32
#define QP_HIST_TOP_COUNT 16
#define QP_HIST_BAR_WIDTH 16
#define QP_HIST_PERCENT_FIELD_WIDTH 7
#define QP_HIST_REPORTER_JOIN_TIMEOUT_SEC 2
#define QP_HIST_NDJSON_SCHEMA_VERSION 2
#define QP_HIST_QPN_EMPTY UINT32_MAX

_Static_assert(sizeof(struct qp_hist_qp_meta) == 16,
	       "QP histogram metadata ABI changed");

enum qp_hist_buffer_state {
	QP_HIST_FREE,
	QP_HIST_ACTIVE,
	QP_HIST_READY,
	QP_HIST_PROCESSING,
};

struct qp_hist_buffer {
	int state;
	uint64_t first_epoch;
	uint64_t last_epoch;
	uint64_t planned_start_ns;
	uint64_t planned_end_ns;
	uint64_t actual_start_ns;
	uint64_t actual_end_ns;
	uint64_t total_tx_ops;
	uint64_t total_rx_ops;
	uint64_t *tx_ops;
	uint64_t *rx_ops;
};

struct qp_hist_runtime {
	struct qp_hist_config config;
	struct qp_hist_qp_meta *meta;
	uint32_t *qpn_keys;
	uint32_t *qpn_values;
	size_t qpn_map_size;
	uint16_t *port_ids;
	uint32_t *qp_port_groups;
	uint32_t *port_qp_counts;
	double *port_sums;
	double *port_means;
	double *port_variances;
	uint32_t port_group_count;
	uint32_t qp_count;
	uint32_t direction_mask;
	uint32_t cq_mod;

	struct qp_hist_buffer buffers[QP_HIST_BUFFER_COUNT];
	unsigned int active_buffer;
	uint64_t base_ns;
	uint64_t interval_ns;
	uint64_t closed_epoch;
	uint64_t min_close_epoch;
	uint64_t requested_epoch;
	int sample_active;
	int sample_started;
	int stopping;

	pthread_mutex_t lock;
	pthread_cond_t cond;
	pthread_t timer_thread;
	pthread_t reporter_thread;
	int timer_created;
	int reporter_created;

	int output_fd;
	double *rates;
	double *previous_tx_rates;
	double *previous_rx_rates;
	double previous_tx_total_rate;
	double previous_rx_total_rate;
	double previous_combined_rate;
	uint64_t previous_last_epoch;
	int previous_epoch_valid;
	uint64_t reported_epochs;
	uint64_t coalesced_epochs;
	uint64_t dropped_complete_epochs;
	uint64_t ndjson_failed_epochs;
	int ndjson_error;
	double worst_deviation;
	uint32_t worst_qp;
	uint16_t worst_port;
	enum qp_hist_direction worst_direction;
	uint64_t worst_epoch;
	int worst_valid;
	int reporter_cancelled;
	int aborted;
	struct qp_hist_abort_info abort_info;
	char abort_status_name[64];
};

uint64_t qp_hist_monotonic_ns(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now))
		return 0;

	return (uint64_t)now.tv_sec * 1000000000ULL + now.tv_nsec;
}

static struct timespec ns_to_timespec(uint64_t ns)
{
	struct timespec ts;

	ts.tv_sec = ns / 1000000000ULL;
	ts.tv_nsec = ns % 1000000000ULL;
	return ts;
}

static int buffer_state(const struct qp_hist_buffer *buffer)
{
	return __atomic_load_n(&buffer->state, __ATOMIC_ACQUIRE);
}

static void set_buffer_state(struct qp_hist_buffer *buffer, int state)
{
	__atomic_store_n(&buffer->state, state, __ATOMIC_RELEASE);
}

static uint64_t requested_epoch(const struct qp_hist_runtime *runtime)
{
	return __atomic_load_n(&runtime->requested_epoch, __ATOMIC_ACQUIRE);
}

static void publish_requested_epoch(struct qp_hist_runtime *runtime,
				    uint64_t epoch)
{
	uint64_t old = requested_epoch(runtime);

	while (old < epoch &&
	       !__atomic_compare_exchange_n(&runtime->requested_epoch, &old,
					    epoch, 0, __ATOMIC_RELEASE,
					    __ATOMIC_RELAXED))
		;
}

static int has_ready_buffer(const struct qp_hist_runtime *runtime)
{
	unsigned int i;

	for (i = 0; i < QP_HIST_BUFFER_COUNT; i++)
		if (buffer_state(&runtime->buffers[i]) == QP_HIST_READY)
			return 1;

	return 0;
}

static int oldest_ready_buffer(const struct qp_hist_runtime *runtime)
{
	uint64_t oldest = UINT64_MAX;
	int selected = -1;
	unsigned int i;

	for (i = 0; i < QP_HIST_BUFFER_COUNT; i++) {
		const struct qp_hist_buffer *buffer = &runtime->buffers[i];

		if (buffer_state(buffer) == QP_HIST_READY &&
		    buffer->first_epoch < oldest) {
			oldest = buffer->first_epoch;
			selected = i;
		}
	}

	return selected;
}

static int free_buffer(const struct qp_hist_runtime *runtime)
{
	unsigned int i;

	for (i = 0; i < QP_HIST_BUFFER_COUNT; i++)
		if (buffer_state(&runtime->buffers[i]) == QP_HIST_FREE)
			return i;

	return -1;
}

static double operation_rate(const struct qp_hist_runtime *runtime,
			     uint64_t operations, uint64_t elapsed_ns)
{
	long double bytes;

	if (!elapsed_ns)
		return 0.0;

	bytes = (long double)operations * runtime->config.message_size;
	if (runtime->config.report_gbits)
		return (double)(bytes * 8.0L / elapsed_ns);

	return (double)(bytes * 1000000000.0L /
			((long double)elapsed_ns * 1048576.0L));
}

static double operation_mpps(uint64_t operations, uint64_t elapsed_ns)
{
	if (!elapsed_ns)
		return 0.0;

	return (double)((long double)operations * 1000.0L / elapsed_ns);
}

static const char *rate_unit(const struct qp_hist_runtime *runtime)
{
	return runtime->config.report_gbits ? "Gbit/sec" : "MiB/sec";
}

static size_t qpn_hash(uint32_t qpn, size_t mask)
{
	return ((size_t)qpn * 2654435761U) & mask;
}

static int init_qpn_map(struct qp_hist_runtime *runtime)
{
	size_t map_size = 1;
	size_t slot;
	uint32_t i;

	while (map_size < (size_t)runtime->qp_count * 2) {
		if (map_size > SIZE_MAX / 2)
			return -1;
		map_size <<= 1;
	}
	runtime->qpn_keys = malloc(map_size * sizeof(*runtime->qpn_keys));
	runtime->qpn_values = malloc(map_size * sizeof(*runtime->qpn_values));
	if (!runtime->qpn_keys || !runtime->qpn_values)
		return -1;
	for (slot = 0; slot < map_size; slot++)
		runtime->qpn_values[slot] = QP_HIST_QPN_EMPTY;
	runtime->qpn_map_size = map_size;

	for (i = 0; i < runtime->qp_count; i++) {
		size_t slot = qpn_hash(runtime->meta[i].hardware_qpn,
				       map_size - 1);

		while (runtime->qpn_values[slot] != QP_HIST_QPN_EMPTY) {
			if (runtime->qpn_keys[slot] ==
				runtime->meta[i].hardware_qpn)
				return -1;
			slot = (slot + 1) & (map_size - 1);
		}
		runtime->qpn_keys[slot] = runtime->meta[i].hardware_qpn;
		runtime->qpn_values[slot] = i;
	}

	return 0;
}

static int init_port_groups(struct qp_hist_runtime *runtime)
{
	uint32_t *by_port;
	uint32_t i;
	size_t port;

	by_port = malloc(((size_t)UINT16_MAX + 1) * sizeof(*by_port));
	runtime->port_ids = malloc(runtime->qp_count *
		sizeof(*runtime->port_ids));
	runtime->qp_port_groups = malloc(runtime->qp_count *
					 sizeof(*runtime->qp_port_groups));
	runtime->port_qp_counts = calloc(runtime->qp_count,
					 sizeof(*runtime->port_qp_counts));
	runtime->port_sums = calloc(runtime->qp_count,
		sizeof(*runtime->port_sums));
	runtime->port_means = calloc(runtime->qp_count,
		sizeof(*runtime->port_means));
	runtime->port_variances = calloc(runtime->qp_count,
					 sizeof(*runtime->port_variances));
	if (!by_port || !runtime->port_ids || !runtime->qp_port_groups ||
	    !runtime->port_qp_counts || !runtime->port_sums ||
	    !runtime->port_means || !runtime->port_variances) {
		free(by_port);
		return -1;
	}
	for (port = 0; port <= UINT16_MAX; port++)
		by_port[port] = UINT32_MAX;

	for (i = 0; i < runtime->qp_count; i++) {
		uint16_t port_id = runtime->meta[i].port_id;
		uint32_t group = by_port[port_id];

		if (group == UINT32_MAX) {
			group = runtime->port_group_count++;
			by_port[port_id] = group;
			runtime->port_ids[group] = port_id;
		}
		runtime->qp_port_groups[i] = group;
		runtime->port_qp_counts[group]++;
	}
	free(by_port);
	return 0;
}

static double qp_reference_mean(const struct qp_hist_runtime *runtime,
				uint32_t qp)
{
	return runtime->port_means[runtime->qp_port_groups[qp]];
}

static void update_worst_deviation(struct qp_hist_runtime *runtime,
				   double deviation, uint32_t qp,
				   uint64_t epoch,
				   enum qp_hist_direction direction)
{
	double absolute = fabs(deviation);

	if (absolute < 0.0005) {
		deviation = 0.0;
		absolute = 0.0;
	}
	if (!runtime->worst_valid || absolute > fabs(
		runtime->worst_deviation)) {
		runtime->worst_deviation = deviation;
		runtime->worst_qp = runtime->meta[qp].global_qp_id;
		runtime->worst_port = runtime->meta[qp].port_id;
		runtime->worst_direction = direction;
		runtime->worst_epoch = epoch;
		runtime->worst_valid = 1;
	}
}

static const char *direction_name(enum qp_hist_direction direction)
{
	return direction == QP_HIST_TX ? "TX" : "RX";
}

static void print_previous_change(FILE *stream, int comparable,
				  double current, double previous,
				  int align_field)
{
	double change;

	if (!comparable || previous <= 0.0) {
		fprintf(stream, "%*s",
			align_field ? QP_HIST_PERCENT_FIELD_WIDTH : 0, "N/A");
		return;
	}
	change = (current - previous) * 100.0 / previous;
	if (fabs(change) < 0.05)
		change = 0.0;
	if (align_field)
		fprintf(stream, "%*.1f%%", QP_HIST_PERCENT_FIELD_WIDTH - 1,
			change);
	else
		fprintf(stream, "%.1f%%", change);
}

struct qp_hist_row_layout {
	const uint64_t *operations;
	uint64_t elapsed_ns;
	double max_rate;
	unsigned int label_width;
	int rate_width;
	int mpps_width;
};

static unsigned int unsigned_digits(uint32_t value, uint32_t base)
{
	unsigned int digits = 1;

	while (value >= base) {
		value /= base;
		digits++;
	}
	return digits;
}

static unsigned int qp_label_width(uint32_t max_qp_id, uint32_t max_qpn,
				   uint16_t max_port, int include_port)
{
	unsigned int width = 9 + unsigned_digits(max_qp_id, 10) +
		unsigned_digits(max_qpn, 16);

	if (include_port)
		width += 2 + unsigned_digits(max_port, 10);
	return width;
}

static void print_qp_row(struct qp_hist_runtime *runtime, FILE *stream,
			 uint32_t qp, enum qp_hist_direction direction,
			 uint64_t epoch, const double *previous_rates,
			 int compare_previous,
			 const struct qp_hist_row_layout *layout,
			 const char *prefix)
{
	char label[64];
	double mean = qp_reference_mean(runtime, qp);
	double deviation = mean ?
		(runtime->rates[qp] - mean) * 100.0 / mean : 0.0;
	double mpps = operation_mpps(layout->operations[qp],
		layout->elapsed_ns);

	if (fabs(deviation) < 0.05)
		deviation = 0.0;

	if (runtime->port_group_count > 1)
		snprintf(label, sizeof(label), "QP %u [0x%x,p%u]:",
			 runtime->meta[qp].global_qp_id,
			 runtime->meta[qp].hardware_qpn,
			 runtime->meta[qp].port_id);
	else
		snprintf(label, sizeof(label), "QP %u [0x%x]:",
			 runtime->meta[qp].global_qp_id,
			 runtime->meta[qp].hardware_qpn);
	fprintf(stream, "%s%-*s ", prefix, layout->label_width, label);
	{
		unsigned int bars = layout->max_rate > 0.0 ?
			(unsigned int)(runtime->rates[qp] * QP_HIST_BAR_WIDTH /
				       layout->max_rate + 0.5) : 0;
		unsigned int i;

		if (bars > QP_HIST_BAR_WIDTH)
			bars = QP_HIST_BAR_WIDTH;
		for (i = 0; i < bars; i++)
			fputs("█", stream);
		for (; i < QP_HIST_BAR_WIDTH; i++)
			fputc(' ', stream);
	}
	fprintf(stream, " %*.3f %s | %*.3f Mpps | ", layout->rate_width,
		runtime->rates[qp], rate_unit(runtime), layout->mpps_width,
			mpps);
	if (mean && deviation)
		fprintf(stream, "%+*.1f%% (vs aver)",
			QP_HIST_PERCENT_FIELD_WIDTH - 1, deviation);
	else if (mean)
		fprintf(stream, "%*.1f%% (vs aver)",
			QP_HIST_PERCENT_FIELD_WIDTH - 1, 0.0);
	else
		fprintf(stream, "%*s (vs aver)",
			QP_HIST_PERCENT_FIELD_WIDTH, "N/A");
	fprintf(stream, " | ");
	print_previous_change(stream, compare_previous, runtime->rates[qp],
			      previous_rates[qp], 1);
	fprintf(stream, " (vs prev)");
	fputc('\n', stream);
	if (mean)
		update_worst_deviation(runtime, deviation, qp, epoch,
			direction);
}

static void print_top_bottom(struct qp_hist_runtime *runtime, FILE *stream,
			     uint64_t epoch,
			     enum qp_hist_direction direction,
			     const double *previous_rates,
			     int compare_previous,
			     const struct qp_hist_row_layout *layout)
{
	uint32_t low[QP_HIST_TOP_COUNT] = {0};
	uint32_t high[QP_HIST_TOP_COUNT] = {0};
	unsigned int low_count = 0, high_count = 0;
	uint32_t i;

	for (i = 0; i < runtime->qp_count; i++) {
		unsigned int pos;

		for (pos = 0; pos < low_count; pos++)
			if (runtime->rates[i] < runtime->rates[low[pos]])
				break;
		if (pos < QP_HIST_TOP_COUNT) {
			unsigned int move;
			if (low_count < QP_HIST_TOP_COUNT)
				low_count++;
			for (move = low_count - 1; move > pos; move--)
				low[move] = low[move - 1];
			low[pos] = i;
		}

		for (pos = 0; pos < high_count; pos++)
			if (runtime->rates[i] > runtime->rates[high[pos]] ||
			    (runtime->rates[i] == runtime->rates[high[pos]] &&
			     i > high[pos]))
				break;
		if (pos < QP_HIST_TOP_COUNT) {
			unsigned int move;
			if (high_count < QP_HIST_TOP_COUNT)
				high_count++;
			for (move = high_count - 1; move > pos; move--)
				high[move] = high[move - 1];
			high[pos] = i;
		}
	}

	fprintf(stream, "Lowest QPs:\n");
	for (i = 0; i < low_count; i++)
		print_qp_row(runtime, stream, low[i], direction, epoch,
			     previous_rates, compare_previous, layout, "  ");

	fprintf(stream, "Highest QPs:\n");
	for (i = 0; i < high_count; i++)
		print_qp_row(runtime, stream, high[i], direction, epoch,
			     previous_rates, compare_previous, layout, "  ");
}

static void report_direction(struct qp_hist_runtime *runtime,
			     const struct qp_hist_buffer *buffer,
			     enum qp_hist_direction direction,
			     FILE *stream, int compare_previous)
{
	const uint64_t *operations = direction == QP_HIST_TX ?
		buffer->tx_ops : buffer->rx_ops;
	double *previous_rates = direction == QP_HIST_TX ?
		runtime->previous_tx_rates : runtime->previous_rx_rates;
	double *previous_total_rate = direction == QP_HIST_TX ?
		&runtime->previous_tx_total_rate :
			&runtime->previous_rx_total_rate;
	uint64_t total_ops = direction == QP_HIST_TX ?
		buffer->total_tx_ops : buffer->total_rx_ops;
	uint64_t elapsed_ns = buffer->actual_end_ns - buffer->actual_start_ns;
	struct qp_hist_row_layout layout = {
		.operations = operations,
		.elapsed_ns = elapsed_ns,
	};
	double total_rate, max_rate = 0.0;
	double total_mpps, max_mpps;
	uint64_t checked_ops = 0;
	uint64_t max_ops = 0;
	uint32_t max_qp_id = 0;
	uint32_t max_qpn = 0;
	uint16_t max_port = 0;
	uint32_t i;

	memset(runtime->port_sums, 0,
	       runtime->port_group_count * sizeof(*runtime->port_sums));
	memset(runtime->port_variances, 0,
	       runtime->port_group_count * sizeof(*runtime->port_variances));
	for (i = 0; i < runtime->qp_count; i++) {
		uint32_t group = runtime->qp_port_groups[i];

		runtime->rates[i] = operation_rate(runtime, operations[i],
			elapsed_ns);
		checked_ops += operations[i];
		runtime->port_sums[group] += runtime->rates[i];
		if (runtime->rates[i] > max_rate)
			max_rate = runtime->rates[i];
		if (operations[i] > max_ops)
			max_ops = operations[i];
		if (runtime->meta[i].global_qp_id > max_qp_id)
			max_qp_id = runtime->meta[i].global_qp_id;
		if (runtime->meta[i].hardware_qpn > max_qpn)
			max_qpn = runtime->meta[i].hardware_qpn;
		if (runtime->meta[i].port_id > max_port)
			max_port = runtime->meta[i].port_id;
	}

	for (i = 0; i < runtime->port_group_count; i++)
		runtime->port_means[i] = runtime->port_qp_counts[i] ?
			runtime->port_sums[i] / runtime->port_qp_counts[i] :
				0.0;
	for (i = 0; i < runtime->qp_count; i++) {
		uint32_t group = runtime->qp_port_groups[i];
		double delta = runtime->rates[i] - runtime->port_means[group];

		runtime->port_variances[group] += delta * delta;
	}
	for (i = 0; i < runtime->port_group_count; i++)
		if (runtime->port_qp_counts[i])
			runtime->port_variances[i] /=
				runtime->port_qp_counts[i];
	total_rate = operation_rate(runtime, total_ops, elapsed_ns);
	total_mpps = operation_mpps(total_ops, elapsed_ns);
	max_mpps = operation_mpps(max_ops, elapsed_ns);
	layout.max_rate = max_rate;
	layout.label_width = qp_label_width(max_qp_id, max_qpn, max_port,
					   runtime->port_group_count > 1);
	layout.rate_width = snprintf(NULL, 0, "%.3f", max_rate);
	layout.mpps_width = snprintf(NULL, 0, "%.3f", max_mpps);

	fprintf(stream, "%-3s %.3f %s | %.3f Mpps", direction_name(direction),
		total_rate, rate_unit(runtime), total_mpps);
	if (runtime->port_group_count == 1) {
		double cv = runtime->port_means[0] ?
			sqrt(runtime->port_variances[0]) * 100.0 /
			runtime->port_means[0] : 0.0;

		fprintf(stream, " | Avg/QP %.3f | CV ", runtime->port_means[0]);
		if (runtime->port_means[0])
			fprintf(stream, "%.2f%%", cv);
		else
			fprintf(stream, "N/A");
	}
	fprintf(stream, " | ");
	print_previous_change(stream, compare_previous, total_rate,
			      *previous_total_rate, 1);
	fprintf(stream, " (vs prev)\n");
	if (runtime->port_group_count > 1)
		for (i = 0; i < runtime->port_group_count; i++) {
			double cv = runtime->port_means[i] ?
				sqrt(runtime->port_variances[i]) * 100.0 /
				runtime->port_means[i] : 0.0;

			fprintf(stream,
				"  Port %u | QPs %u | Avg/QP %.3f | CV ",
				runtime->port_ids[i],
					runtime->port_qp_counts[i],
				runtime->port_means[i]);
			if (runtime->port_means[i])
				fprintf(stream, "%.2f%%\n", cv);
			else
				fprintf(stream, "N/A\n");
		}

	if (runtime->config.full_output ||
	    runtime->qp_count <= QP_HIST_FULL_THRESHOLD) {
		for (i = 0; i < runtime->qp_count; i++)
			print_qp_row(runtime, stream, i, direction,
				     buffer->last_epoch, previous_rates,
				     compare_previous, &layout, "");
	} else {
		uint32_t buckets[6] = {0};

		for (i = 0; i < runtime->qp_count; i++) {
			double mean = qp_reference_mean(runtime, i);
			double deviation = mean ?
				(runtime->rates[i] - mean) * 100.0 / mean : 0.0;
			if (!operations[i])
				buckets[0]++;
			else if (deviation <= -20.0)
				buckets[1]++;
			else if (deviation < -5.0)
				buckets[2]++;
			else if (deviation <= 5.0)
				buckets[3]++;
			else if (deviation < 20.0)
				buckets[4]++;
			else
				buckets[5]++;
			if (mean)
				update_worst_deviation(runtime, deviation, i,
						       buffer->last_epoch,
					    direction);
		}
		fprintf(stream,
			"Deviation buckets: idle=%u <=-20%%=%u -20..-5%%=%u "
			"-5..+5%%=%u +5..+20%%=%u >=+20%%=%u\n",
			buckets[0], buckets[1], buckets[2], buckets[3],
			buckets[4], buckets[5]);
		print_top_bottom(runtime, stream, buffer->last_epoch, direction,
				 previous_rates, compare_previous, &layout);
	}

	if (checked_ops != total_ops)
		fprintf(stream, "WARNING: QP operation sum %llu "
			"differs from local total %llu\n",
			(unsigned long long)checked_ops,
			(unsigned long long)total_ops);

	memcpy(previous_rates, runtime->rates,
	       runtime->qp_count * sizeof(*previous_rates));
	*previous_total_rate = total_rate;
}

static int record_ndjson_error(struct qp_hist_runtime *runtime, int error)
{
	if (!error)
		error = EIO;
	if (!runtime->ndjson_error) {
		runtime->ndjson_error = error;
		if (runtime->output_fd >= 0) {
			close(runtime->output_fd);
			runtime->output_fd = -1;
		}
		fprintf(stderr, "WARNING: QP histogram NDJSON write "
			"failed for %s: %s\n",
			runtime->config.output_file, strerror(error));
	}
	return -1;
}

static int write_ndjson_line(struct qp_hist_runtime *runtime,
			     const char *line, size_t line_size)
{
	size_t written = 0;
	off_t start_offset;
	int saved_errno = 0;

	if (!runtime->config.output_file)
		return 0;
	if (runtime->ndjson_error || runtime->output_fd < 0)
		return -1;

	start_offset = lseek(runtime->output_fd, 0, SEEK_CUR);
	while (written < line_size) {
		ssize_t rc = write(runtime->output_fd, line + written,
				   line_size - written);

		if (rc > 0) {
			written += (size_t)rc;
			continue;
		}
		if (rc < 0 && errno == EINTR)
			continue;
		saved_errno = rc < 0 && errno ? errno : EIO;
		break;
	}
	if (!saved_errno)
		return 0;
	if (start_offset >= 0) {
		(void)ftruncate(runtime->output_fd, start_offset);
		(void)lseek(runtime->output_fd, start_offset, SEEK_SET);
	}
	return record_ndjson_error(runtime, saved_errno);
}

static int write_ndjson(struct qp_hist_runtime *runtime,
			const struct qp_hist_buffer *buffer)
{
	char *line = NULL;
	size_t line_size = 0;
	FILE *stream = NULL;
	int failed = 0;
	int saved_errno = 0;
	int rc;
	uint32_t i;

	if (!runtime->config.output_file)
		return 0;
	if (runtime->ndjson_error || runtime->output_fd < 0)
		return -1;

	stream = open_memstream(&line, &line_size);
	if (!stream)
		return record_ndjson_error(runtime, errno ? errno : ENOMEM);

#define NDJSON_PRINT(...) \
	do { \
		if (!failed && fprintf(stream, __VA_ARGS__) < 0) \
			failed = 1; \
	} while (0)

	NDJSON_PRINT(
		"{\"schema_version\":%u,\"record_type\":\"frame\","
		"\"worker_id\":%u,"
		"\"first_epoch\":%llu,\"last_epoch\":%llu,"
		"\"planned_start_ns\":%llu,\"planned_end_ns\":%llu,"
		"\"actual_start_ns\":%llu,\"actual_end_ns\":%llu,"
		"\"message_size\":%llu,\"direction_mask\":%u,\"cq_mod\":%u,"
		"\"tx_total_ops\":%llu,\"rx_total_ops\":%llu,"
		"\"qps\":[",
		QP_HIST_NDJSON_SCHEMA_VERSION, runtime->config.worker_id,
		(unsigned long long)buffer->first_epoch,
		(unsigned long long)buffer->last_epoch,
		(unsigned long long)buffer->planned_start_ns,
		(unsigned long long)buffer->planned_end_ns,
		(unsigned long long)buffer->actual_start_ns,
		(unsigned long long)buffer->actual_end_ns,
		(unsigned long long)runtime->config.message_size,
		runtime->direction_mask, runtime->cq_mod,
		(unsigned long long)buffer->total_tx_ops,
		(unsigned long long)buffer->total_rx_ops);
	for (i = 0; i < runtime->qp_count; i++)
		NDJSON_PRINT(
			"%s{\"global_qp_id\":%u,\"local_qp_index\":%u,"
			"\"qpn\":%u,\"port\":%u,\"tx_ops\":%llu,"
			"\"rx_ops\":%llu}",
			i ? "," : "", runtime->meta[i].global_qp_id,
			runtime->meta[i].local_qp_index,
			runtime->meta[i].hardware_qpn,
			runtime->meta[i].port_id,
			(unsigned long long)buffer->tx_ops[i],
			(unsigned long long)buffer->rx_ops[i]);
	NDJSON_PRINT("]}\n");
#undef NDJSON_PRINT

	if (!failed && (fflush(stream) || ferror(stream)))
		failed = 1;
	if (failed)
		saved_errno = errno ? errno : ENOMEM;
	if (fclose(stream) && !saved_errno)
		saved_errno = errno ? errno : EIO;
	stream = NULL;
	if (saved_errno) {
		free(line);
		return record_ndjson_error(runtime, saved_errno);
	}

	rc = write_ndjson_line(runtime, line, line_size);
	free(line);
	return rc;
}

static const char *abort_reason_name(enum qp_hist_abort_reason reason)
{
	switch (reason) {
	case QP_HIST_ABORT_UNKNOWN_SRQ_QPN:
		return "unknown_srq_qpn";
	default:
		return "unknown";
	}
}

static int write_ndjson_abort(struct qp_hist_runtime *runtime)
{
	char *line = NULL;
	size_t line_size = 0;
	FILE *stream;
	int saved_errno = 0;
	int rc;

	if (!runtime->config.output_file)
		return 0;
	if (runtime->ndjson_error || runtime->output_fd < 0)
		return -1;

	stream = open_memstream(&line, &line_size);
	if (!stream)
		return record_ndjson_error(runtime, errno ? errno : ENOMEM);
	if (fprintf(stream,
		    "{\"schema_version\":%u,\"record_type\":\"session_abort\","
		    "\"worker_id\":%u,\"reason\":\"%s\","
		    "\"cqe_qpn\":%u,\"wc_opcode\":%u,\"wc_status\":%u,"
		    "\"wr_id\":%llu,\"local_qp_count\":%u,"
		    "\"published_epochs\":%llu,"
		    "\"discarded_active_window\":true}\n",
		    QP_HIST_NDJSON_SCHEMA_VERSION, runtime->config.worker_id,
		    abort_reason_name(runtime->abort_info.reason),
		    runtime->abort_info.cqe_qpn, runtime->abort_info.wc_opcode,
		    runtime->abort_info.wc_status,
		    (unsigned long long)runtime->abort_info.wr_id,
		    runtime->abort_info.local_qp_count,
		    (unsigned long long)runtime->reported_epochs) < 0 ||
	    fflush(stream) || ferror(stream))
		saved_errno = errno ? errno : ENOMEM;
	if (fclose(stream) && !saved_errno)
		saved_errno = errno ? errno : EIO;
	if (saved_errno) {
		free(line);
		return record_ndjson_error(runtime, saved_errno);
	}
	rc = write_ndjson_line(runtime, line, line_size);
	free(line);
	return rc;
}

static void cancel_stdout_frame(void *opaque)
{
	#ifdef __GLIBC__
	__fpurge(opaque);
	#endif
	funlockfile(opaque);
}

static void report_buffer(struct qp_hist_runtime *runtime,
			  const struct qp_hist_buffer *buffer)
{
	uint64_t epoch_count = buffer->last_epoch - buffer->first_epoch + 1;
	uint64_t elapsed_ns = buffer->actual_end_ns - buffer->actual_start_ns;
	uint64_t close_lag = buffer->actual_end_ns > buffer->planned_end_ns ?
		buffer->actual_end_ns - buffer->planned_end_ns : 0;
	int compare_previous = epoch_count == 1 &&
		runtime->previous_epoch_valid &&
		buffer->first_epoch == runtime->previous_last_epoch + 1;
	uint32_t active_qps = 0;
	uint32_t i;

	for (i = 0; i < runtime->qp_count; i++)
		if (buffer->tx_ops[i] || buffer->rx_ops[i])
			active_qps++;
	if (write_ndjson(runtime, buffer))
		runtime->ndjson_failed_epochs += epoch_count;

	flockfile(stdout);
	pthread_cleanup_push(cancel_stdout_frame, stdout);
	fprintf(stdout, "========================================"
		"========================================\n");
	if (epoch_count == 1)
		fprintf(stdout,
			"QP HISTOGRAM Epoch %llu | %.3f ms | QPs %u/%u | "
			"CQ mod %u | lag %.3f us\n",
			(unsigned long long)buffer->last_epoch,
			(double)elapsed_ns / 1000000.0, active_qps,
			runtime->qp_count, runtime->cq_mod,
			(double)close_lag / 1000.0);
	else
		fprintf(stdout,
			"QP HISTOGRAM Epoch %llu-%llu | %.3f ms | QPs %u/%u | "
			"CQ mod %u | lag %.3f us | COALESCED %llu\n",
			(unsigned long long)buffer->first_epoch,
			(unsigned long long)buffer->last_epoch,
			(double)elapsed_ns / 1000000.0, active_qps,
			runtime->qp_count, runtime->cq_mod,
			(double)close_lag / 1000.0,
			(unsigned long long)epoch_count);
	fputc('\n', stdout);

	if (runtime->direction_mask & QP_HIST_TX)
		report_direction(runtime, buffer, QP_HIST_TX, stdout,
				 compare_previous);
	if ((runtime->direction_mask & QP_HIST_TX) &&
	    (runtime->direction_mask & QP_HIST_RX))
		fputc('\n', stdout);
	if (runtime->direction_mask & QP_HIST_RX)
		report_direction(runtime, buffer, QP_HIST_RX, stdout,
				 compare_previous);
	if ((runtime->direction_mask & (QP_HIST_TX | QP_HIST_RX)) ==
	    (QP_HIST_TX | QP_HIST_RX)) {
		double combined_rate =
			operation_rate(runtime, buffer->total_tx_ops,
				elapsed_ns) +
			operation_rate(runtime, buffer->total_rx_ops,
				elapsed_ns);
		double combined_mpps =
			operation_mpps(buffer->total_tx_ops, elapsed_ns) +
			operation_mpps(buffer->total_rx_ops, elapsed_ns);

		fprintf(stdout, "\nTOTAL TX+RX  %.3f %s | %.3f Mpps | ",
			combined_rate, rate_unit(runtime), combined_mpps);
		print_previous_change(stdout, compare_previous, combined_rate,
				      runtime->previous_combined_rate, 1);
		fprintf(stdout, " (vs prev)\n");
		runtime->previous_combined_rate = combined_rate;
	}
	fprintf(stdout, "========================================"
		"========================================\n");
	fflush(stdout);
	pthread_cleanup_pop(0);
	funlockfile(stdout);

	runtime->reported_epochs += epoch_count;
	if (epoch_count > 1)
		runtime->coalesced_epochs += epoch_count;
	runtime->previous_epoch_valid = epoch_count == 1;
	runtime->previous_last_epoch = buffer->last_epoch;
}

static void clear_buffer(struct qp_hist_runtime *runtime,
			 struct qp_hist_buffer *buffer)
{
	memset(buffer->tx_ops, 0, runtime->qp_count * sizeof(*buffer->tx_ops));
	memset(buffer->rx_ops, 0, runtime->qp_count * sizeof(*buffer->rx_ops));
	buffer->first_epoch = 0;
	buffer->last_epoch = 0;
	buffer->planned_start_ns = 0;
	buffer->planned_end_ns = 0;
	buffer->actual_start_ns = 0;
	buffer->actual_end_ns = 0;
	buffer->total_tx_ops = 0;
	buffer->total_rx_ops = 0;
}

static void *reporter_main(void *opaque)
{
	struct qp_hist_runtime *runtime = opaque;
	int old_cancel_state;

	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel_state);

#ifdef __linux__
	if (runtime->config.reporter_cpu >= 0) {
		cpu_set_t affinity;
		CPU_ZERO(&affinity);
		CPU_SET(runtime->config.reporter_cpu, &affinity);
		if (pthread_setaffinity_np(pthread_self(), sizeof(affinity),
					   &affinity))
			fprintf(stderr, "WARNING: failed to bind QP histogram "
				"reporter to CPU %d\n",
				runtime->config.reporter_cpu);
	}
#endif

	for (;;) {
		int index;
		struct qp_hist_buffer *buffer;

		pthread_mutex_lock(&runtime->lock);
		while (!has_ready_buffer(runtime) && !runtime->stopping)
			pthread_cond_wait(&runtime->cond, &runtime->lock);
		index = oldest_ready_buffer(runtime);
		if (index < 0 && runtime->stopping) {
			pthread_mutex_unlock(&runtime->lock);
			break;
		}
		buffer = &runtime->buffers[index];
		set_buffer_state(buffer, QP_HIST_PROCESSING);
		pthread_mutex_unlock(&runtime->lock);

		pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
		report_buffer(runtime, buffer);
		pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
		clear_buffer(runtime, buffer);
		set_buffer_state(buffer, QP_HIST_FREE);

		pthread_mutex_lock(&runtime->lock);
		pthread_cond_broadcast(&runtime->cond);
		pthread_mutex_unlock(&runtime->lock);
	}
	pthread_setcancelstate(old_cancel_state, NULL);

	return NULL;
}

static void *timer_main(void *opaque)
{
	struct qp_hist_runtime *runtime = opaque;

	pthread_mutex_lock(&runtime->lock);
	while (!runtime->sample_active && !runtime->stopping)
		pthread_cond_wait(&runtime->cond, &runtime->lock);

	while (!runtime->stopping) {
		uint64_t next_epoch = requested_epoch(runtime) + 1;
		uint64_t deadline_ns = runtime->base_ns +
			next_epoch * runtime->interval_ns;
		struct timespec deadline = ns_to_timespec(deadline_ns);
		int rc = pthread_cond_timedwait(&runtime->cond, &runtime->lock,
						&deadline);

		if (runtime->stopping)
			break;
		if (rc == ETIMEDOUT || qp_hist_monotonic_ns() >= deadline_ns) {
			uint64_t now_ns = qp_hist_monotonic_ns();
			uint64_t completed = now_ns > runtime->base_ns ?
				(now_ns - runtime->base_ns) /
					runtime->interval_ns : 0;
			publish_requested_epoch(runtime, completed);
		}
	}
	pthread_mutex_unlock(&runtime->lock);
	return NULL;
}

static void free_runtime(struct qp_hist_runtime *runtime)
{
	unsigned int i;

	if (!runtime)
		return;
	if (runtime->output_fd >= 0)
		close(runtime->output_fd);
	for (i = 0; i < QP_HIST_BUFFER_COUNT; i++) {
		free(runtime->buffers[i].tx_ops);
		free(runtime->buffers[i].rx_ops);
	}
	free(runtime->rates);
	free(runtime->previous_rx_rates);
	free(runtime->previous_tx_rates);
	free(runtime->port_variances);
	free(runtime->port_means);
	free(runtime->port_sums);
	free(runtime->port_qp_counts);
	free(runtime->qp_port_groups);
	free(runtime->port_ids);
	free(runtime->qpn_values);
	free(runtime->qpn_keys);
	free(runtime->meta);
	pthread_cond_destroy(&runtime->cond);
	pthread_mutex_destroy(&runtime->lock);
	free(runtime);
}

static void stop_threads(struct qp_hist_runtime *runtime)
{
	int join_rc;

	if (!runtime || runtime->stopping)
		return;

	__atomic_store_n(&runtime->sample_active, 0, __ATOMIC_RELEASE);
	pthread_mutex_lock(&runtime->lock);
	runtime->stopping = 1;
	pthread_cond_broadcast(&runtime->cond);
	pthread_mutex_unlock(&runtime->lock);

	if (runtime->timer_created) {
		pthread_join(runtime->timer_thread, NULL);
		runtime->timer_created = 0;
	}
	if (runtime->reporter_created) {
		#ifdef __linux__
		struct timespec deadline;

		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += QP_HIST_REPORTER_JOIN_TIMEOUT_SEC;
		join_rc = pthread_timedjoin_np(runtime->reporter_thread, NULL,
					       &deadline);
		if (join_rc == ETIMEDOUT) {
			runtime->reporter_cancelled = 1;
			fprintf(stderr, "WARNING: cancelling blocked QP "
				"histogram reporter\n");
			pthread_cancel(runtime->reporter_thread);
			pthread_join(runtime->reporter_thread, NULL);
		} else if (join_rc) {
			pthread_join(runtime->reporter_thread, NULL);
		}
		#else
		(void)join_rc;
		pthread_join(runtime->reporter_thread, NULL);
		#endif
		runtime->reporter_created = 0;
	}
}

static int mul_size_overflow(size_t a, size_t b, size_t *out)
{
	if (b && a > SIZE_MAX / b)
		return 1;
	*out = a * b;
	return 0;
}

int qp_hist_create(struct qp_hist_runtime **runtime_out,
		   const struct qp_hist_config *config,
		   const struct qp_hist_qp_meta *qp_meta,
		   uint32_t qp_count, uint32_t direction_mask,
		   uint32_t cq_mod)
{
	struct qp_hist_runtime *runtime;
	pthread_condattr_t cond_attr;
	size_t meta_size;
	size_t rates_size;
	size_t ops_size;
	unsigned int i;

	if (!runtime_out)
		return 0;
	*runtime_out = NULL;
	if (!config || !config->enabled)
		return 0;
	if (!qp_meta || !qp_count || !direction_mask || !config->interval_ms ||
	    (direction_mask & ~(QP_HIST_TX | QP_HIST_RX)))
		return 0;
	if (mul_size_overflow((size_t)qp_count,
			      sizeof(struct qp_hist_qp_meta), &meta_size) ||
	    mul_size_overflow((size_t)qp_count, sizeof(double), &rates_size) ||
	    mul_size_overflow((size_t)qp_count, sizeof(uint64_t), &ops_size))
		return -1;

	runtime = calloc(1, sizeof(*runtime));
	if (!runtime)
		return -1;
	runtime->output_fd = -1;
	runtime->config = *config;
	runtime->qp_count = qp_count;
	runtime->direction_mask = direction_mask;
	runtime->cq_mod = cq_mod;
	runtime->interval_ns = (uint64_t)config->interval_ms * 1000000ULL;
	runtime->min_close_epoch = 1;

	runtime->meta = malloc(meta_size);
	runtime->rates = malloc(rates_size);
	runtime->previous_tx_rates = calloc(1, rates_size);
	runtime->previous_rx_rates = calloc(1, rates_size);
	if (!runtime->meta || !runtime->rates || !runtime->previous_tx_rates ||
	    !runtime->previous_rx_rates)
		goto error;
	memcpy(runtime->meta, qp_meta, meta_size);
	if (init_qpn_map(runtime))
		goto error;
	if (init_port_groups(runtime))
		goto error;

	for (i = 0; i < QP_HIST_BUFFER_COUNT; i++) {
		runtime->buffers[i].tx_ops = calloc(1, ops_size);
		runtime->buffers[i].rx_ops = calloc(1, ops_size);
		if (!runtime->buffers[i].tx_ops || !runtime->buffers[i].rx_ops)
			goto error;
		set_buffer_state(&runtime->buffers[i],
				 i == 0 ? QP_HIST_ACTIVE : QP_HIST_FREE);
	}

	if (pthread_mutex_init(&runtime->lock, NULL))
		goto error;
	if (pthread_condattr_init(&cond_attr))
		goto mutex_error;
	if (pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC))
		goto cond_attr_error;
	if (pthread_cond_init(&runtime->cond, &cond_attr))
		goto cond_attr_error;
	pthread_condattr_destroy(&cond_attr);

	if (config->output_file) {
		runtime->output_fd = open(config->output_file,
			O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
		if (runtime->output_fd < 0) {
			fprintf(stderr,
				"Failed to open QP histogram file %s: %s\n",
				config->output_file, strerror(errno));
			goto initialized_error;
		}
	}

	if (pthread_create(&runtime->reporter_thread, NULL, reporter_main,
			   runtime)) {
		fprintf(stderr,
			"Failed to create QP histogram reporter thread\n");
		goto initialized_error;
	}
	runtime->reporter_created = 1;
	if (pthread_create(&runtime->timer_thread, NULL, timer_main, runtime)) {
		fprintf(stderr, "Failed to create QP histogram timer thread\n");
		pthread_mutex_lock(&runtime->lock);
		runtime->stopping = 1;
		pthread_cond_broadcast(&runtime->cond);
		pthread_mutex_unlock(&runtime->lock);
		pthread_join(runtime->reporter_thread, NULL);
		runtime->reporter_created = 0;
		goto initialized_error;
	}
	runtime->timer_created = 1;
	*runtime_out = runtime;
	return 0;

initialized_error:
	if (runtime->output_fd >= 0) {
		close(runtime->output_fd);
		runtime->output_fd = -1;
	}
	pthread_cond_destroy(&runtime->cond);
mutex_error:
	pthread_mutex_destroy(&runtime->lock);
error:
	for (i = 0; i < QP_HIST_BUFFER_COUNT; i++) {
		free(runtime->buffers[i].tx_ops);
		free(runtime->buffers[i].rx_ops);
	}
	free(runtime->rates);
	free(runtime->previous_rx_rates);
	free(runtime->previous_tx_rates);
	free(runtime->port_variances);
	free(runtime->port_means);
	free(runtime->port_sums);
	free(runtime->port_qp_counts);
	free(runtime->qp_port_groups);
	free(runtime->port_ids);
	free(runtime->qpn_values);
	free(runtime->qpn_keys);
	free(runtime->meta);
	free(runtime);
	return -1;

cond_attr_error:
	pthread_condattr_destroy(&cond_attr);
	goto mutex_error;
}

int qp_hist_sample_start(struct qp_hist_runtime *runtime, uint64_t start_ns)
{
	struct qp_hist_buffer *active;

	if (!runtime || runtime->sample_started)
		return 0;
	if (!start_ns)
		return -1;

	active = &runtime->buffers[runtime->active_buffer];
	runtime->base_ns = start_ns;
	active->actual_start_ns = start_ns;
	runtime->sample_started = 1;
	__atomic_store_n(&runtime->sample_active, 1, __ATOMIC_RELEASE);

	pthread_mutex_lock(&runtime->lock);
	pthread_cond_broadcast(&runtime->cond);
	pthread_mutex_unlock(&runtime->lock);
	return 0;
}

void qp_hist_add(struct qp_hist_runtime *runtime,
		 enum qp_hist_direction direction,
		 uint32_t qp_index, uint64_t completed_ops)
{
	struct qp_hist_buffer *active;

	if (!runtime || !__atomic_load_n(&runtime->sample_active,
		__ATOMIC_ACQUIRE) ||
	    qp_index >= runtime->qp_count ||
	    !(runtime->direction_mask & direction))
		return;

	active = &runtime->buffers[runtime->active_buffer];
	if (direction == QP_HIST_TX) {
		active->tx_ops[qp_index] += completed_ops;
		active->total_tx_ops += completed_ops;
	} else {
		active->rx_ops[qp_index] += completed_ops;
		active->total_rx_ops += completed_ops;
	}
}

int qp_hist_qp_index_by_qpn(const struct qp_hist_runtime *runtime,
			    uint32_t hardware_qpn)
{
	size_t slot, probes;

	if (!runtime || !runtime->qpn_map_size)
		return -1;
	slot = qpn_hash(hardware_qpn, runtime->qpn_map_size - 1);
	for (probes = 0; probes < runtime->qpn_map_size; probes++) {
		uint32_t value = runtime->qpn_values[slot];

		if (value == QP_HIST_QPN_EMPTY)
			return -1;
		if (runtime->qpn_keys[slot] == hardware_qpn)
			return (int)value;
		slot = (slot + 1) & (runtime->qpn_map_size - 1);
	}

	return -1;
}

void qp_hist_abort(struct qp_hist_runtime *runtime,
		   const struct qp_hist_abort_info *info)
{
	if (!runtime || !info || runtime->aborted || runtime->stopping)
		return;

	runtime->aborted = 1;
	runtime->abort_info = *info;
	snprintf(runtime->abort_status_name, sizeof(runtime->abort_status_name),
		 "%s", info->wc_status_name ? info->wc_status_name : "unknown");
	runtime->abort_info.wc_status_name = runtime->abort_status_name;

	/*
	 * Do not rotate the active buffer: it is the incomplete window that
	 * triggered the fatal attribution error.  stop_threads() still drains
	 * READY buffers, preserving already completed historical windows.
	 */
	stop_threads(runtime);
	(void)write_ndjson_abort(runtime);

	fprintf(stderr, "========================================"
		"========================================\n");
	fprintf(stderr, "QP HISTOGRAM SESSION ABORTED\n");
	fprintf(stderr, "Reason: %s\n",
		runtime->abort_info.reason == QP_HIST_ABORT_UNKNOWN_SRQ_QPN ?
		"unknown SRQ CQE QPN" : "unknown");
	fprintf(stderr,
		"CQE QPN 0x%x | WC opcode %u | status %u (%s) | "
		"wr_id 0x%llx | Local QPs %u\n",
		runtime->abort_info.cqe_qpn, runtime->abort_info.wc_opcode,
		runtime->abort_info.wc_status,
		runtime->abort_info.wc_status_name,
		(unsigned long long)runtime->abort_info.wr_id,
		runtime->abort_info.local_qp_count);
	fprintf(stderr, "Published epochs: %llu | Coverage %.3f sec\n",
		(unsigned long long)runtime->reported_epochs,
		(double)runtime->reported_epochs * runtime->config.interval_ms /
		1000.0);
	fprintf(stderr,
		"Current active window: discarded | Coalesced %llu | "
		"Reporter cancel %s\n",
		(unsigned long long)runtime->coalesced_epochs,
		runtime->reporter_cancelled ? "yes" : "no");
	if (runtime->ndjson_error)
		fprintf(stderr, "NDJSON error: %s | Unpersisted epochs %llu\n",
			strerror(runtime->ndjson_error),
			(unsigned long long)runtime->ndjson_failed_epochs);
	fprintf(stderr, "========================================"
		"========================================\n");
}

void qp_hist_maybe_rotate(struct qp_hist_runtime *runtime)
{
	struct qp_hist_buffer *old_active, *new_active;
	uint64_t requested;
	uint64_t now_ns;
	int new_index;

	if (!runtime || !__atomic_load_n(&runtime->sample_active,
		__ATOMIC_ACQUIRE))
		return;
	requested = requested_epoch(runtime);
	if (requested < runtime->min_close_epoch ||
	    requested <= runtime->closed_epoch)
		return;

	new_index = free_buffer(runtime);
	if (new_index < 0) {
		runtime->min_close_epoch = requested + 1;
		return;
	}

	now_ns = qp_hist_monotonic_ns();
	if (!now_ns)
		return;
	old_active = &runtime->buffers[runtime->active_buffer];
	new_active = &runtime->buffers[new_index];

	old_active->first_epoch = runtime->closed_epoch + 1;
	old_active->last_epoch = requested;
	old_active->planned_start_ns = runtime->base_ns +
		runtime->closed_epoch * runtime->interval_ns;
	old_active->planned_end_ns = runtime->base_ns +
		requested * runtime->interval_ns;
	old_active->actual_end_ns = now_ns;

	set_buffer_state(new_active, QP_HIST_ACTIVE);
	runtime->active_buffer = new_index;
	new_active->actual_start_ns = now_ns;
	runtime->closed_epoch = requested;
	runtime->min_close_epoch = requested + 1;
	set_buffer_state(old_active, QP_HIST_READY);

	pthread_mutex_lock(&runtime->lock);
	pthread_cond_broadcast(&runtime->cond);
	pthread_mutex_unlock(&runtime->lock);
}

void qp_hist_sample_stop(struct qp_hist_runtime *runtime, uint64_t stop_ns)
{
	uint64_t completed;

	if (!runtime || !runtime->sample_started || runtime->stopping)
		return;

	completed = stop_ns > runtime->base_ns ?
		(stop_ns - runtime->base_ns) / runtime->interval_ns : 0;

	/*
	 * Duration mode can leave the final complete epoch pending when the
	 * traffic loop stops before its next opportunistic rotation.  Publish
	 * and rotate it while sampling is still active; the reporter then
	 * drains the READY buffer during stop_threads(). An unavailable
	 * buffer remains accounted as a dropped complete epoch.
	 */
	publish_requested_epoch(runtime, completed);
	qp_hist_maybe_rotate(runtime);
	__atomic_store_n(&runtime->sample_active, 0, __ATOMIC_RELEASE);
	if (completed > runtime->closed_epoch)
		runtime->dropped_complete_epochs =
			completed - runtime->closed_epoch;

	stop_threads(runtime);
	if (runtime->reporter_cancelled)
		return;

	printf("========================================"
		"========================================\n");
	printf("QP HISTOGRAM SUMMARY | %llu epoch%s | %.3f sec\n",
		(unsigned long long)runtime->reported_epochs,
		runtime->reported_epochs == 1 ? "" : "s",
		(double)runtime->reported_epochs * runtime->config.interval_ms /
			1000.0);
	printf("Dropped %llu | Coalesced %llu | Reporter cancel no\n",
		(unsigned long long)runtime->dropped_complete_epochs,
		(unsigned long long)runtime->coalesced_epochs);
	if (runtime->ndjson_error)
		printf("NDJSON error: %s | Unpersisted epochs %llu\n",
			strerror(runtime->ndjson_error),
			(unsigned long long)runtime->ndjson_failed_epochs);
	if (runtime->worst_valid) {
		printf("Worst QP deviation: ");
		if (runtime->worst_deviation == 0.0)
			printf("0.000%%");
		else
			printf("%+.3f%%", runtime->worst_deviation);
		printf(" | %s QP %u [port %u] | Epoch %llu\n",
			direction_name(runtime->worst_direction),
				runtime->worst_qp,
			runtime->worst_port,
			(unsigned long long)runtime->worst_epoch);
	}
	printf("========================================"
		"========================================\n");
}

void qp_hist_destroy(struct qp_hist_runtime **runtime_out)
{
	struct qp_hist_runtime *runtime;

	if (!runtime_out || !*runtime_out)
		return;
	runtime = *runtime_out;
	if ((runtime->timer_created || runtime->reporter_created) &&
	    !runtime->stopping) {
		if (runtime->sample_started)
			qp_hist_sample_stop(runtime, qp_hist_monotonic_ns());
		else
			stop_threads(runtime);
	}
	free_runtime(runtime);
	*runtime_out = NULL;
}

int qp_hist_is_started(const struct qp_hist_runtime *runtime)
{
	return runtime && runtime->sample_started && !runtime->stopping;
}
