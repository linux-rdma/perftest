#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if !defined(__FreeBSD__)
#include <malloc.h>
#endif
#include <getopt.h>
#include <limits.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <string.h>
#include <ctype.h>
#include <sys/mman.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <pthread.h>
#if defined(__FreeBSD__)
#include <sys/stat.h>
#endif

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif
#ifdef HAVE_SRD
#include <infiniband/efadv.h>
#endif

#include "perftest_resources.h"
#include "raw_ethernet_resources.h"
#include "host_validation.h"
#include "qp_histogram.h"
#include "mlx5_devx.h"

static enum ibv_wr_opcode opcode_verbs_array[] = {IBV_WR_SEND,IBV_WR_SEND_WITH_IMM,IBV_WR_RDMA_WRITE,IBV_WR_RDMA_WRITE_WITH_IMM,IBV_WR_RDMA_READ};
static enum ibv_wr_opcode opcode_atomic_array[] = {IBV_WR_ATOMIC_CMP_AND_SWP,IBV_WR_ATOMIC_FETCH_AND_ADD};

#define CPU_UTILITY "/proc/stat"
#define DC_KEY 0xffeeddcc

/* Initialize dynamic polling context */
static struct dyn_poll_ctx *init_dyn_poll_ctx(struct perftest_parameters *user_param)
{
	struct dyn_poll_ctx *ctx;
	ALLOCATE(ctx, struct dyn_poll_ctx, 1);

	/* Initialize with const config */
	ctx->config.min = 16;
	ctx->config.max = 1024;
	ctx->config.stabilize = 10;
	ctx->config.threshold = 0.85;

	ctx->state.curr_size = user_param->dynamic_cqe_poll ? 1024 : user_param->cqe_poll;
	ctx->state.stable_iters = 0;
	ctx->state.last_ne = 0;

	ctx->stabilization_iters = (user_param->test_type == ITERATIONS) ?
		MIN(user_param->iters / 4, MAX_QP_NUM) :
		MAX(user_param->num_of_qps * 3, 1000);

	return ctx;
}

static __always_inline int poll_cq_adaptive(
	struct ibv_cq *cq,
	struct ibv_wc *wc,
	const struct dyn_cqe_poll_config *config,
	struct dyn_poll_state *state,
	int *dynamic_enabled)
{
	int ne = ibv_poll_cq(cq, state->curr_size, wc);

	if (ne == state->curr_size && state->curr_size < config->max) {
		state->curr_size = (uint16_t)MIN((state->curr_size + ne) / 2, config->max);
		state->stable_iters = 0;
	} else if (ne < state->curr_size * config->threshold) {
		if (state->curr_size > config->min) {
			state->curr_size = (uint16_t)MAX((state->curr_size + ne) / 2, config->min);
			state->stable_iters = 0;
		}
	} else if (ne == state->last_ne) {
		if (++state->stable_iters >= config->stabilize) {
			*dynamic_enabled = 0;
		}
	} else {
		state->stable_iters = 0;
	}
	state->last_ne = ne;

	return ne;
}
static __always_inline int poll_completions(
	struct ibv_cq *cq,
	struct ibv_wc *wc,
	struct dyn_poll_ctx *dyn_ctx,
	uint64_t curr_count,
	int *dynamic_enabled)
{
	if (*dynamic_enabled && curr_count < dyn_ctx->stabilization_iters) {
		return poll_cq_adaptive(
			cq,
			wc,
			&dyn_ctx->config,
			&dyn_ctx->state,
			dynamic_enabled
		);
	}
	return ibv_poll_cq(cq, dyn_ctx->state.curr_size, wc);
}

struct perftest_parameters* duration_param;
struct check_alive_data check_alive_data;

static __always_inline int qp_hist_enabled(const struct pingpong_context *ctx)
{
	return __builtin_expect(ctx->qp_hist != NULL, 0);
}

static int qp_hist_init_context(struct pingpong_context *ctx,
				struct perftest_parameters *user_param)
{
	struct qp_hist_config config;
	struct qp_hist_qp_meta *meta;
	uint32_t directions = 0;
	int rc;
	int i;

	if (!user_param->qp_histogram || ctx->qp_hist)
		return SUCCESS;

	if (user_param->machine == CLIENT || user_param->duplex)
		directions |= QP_HIST_TX;
	if (has_recv_comp(user_param->verb) &&
	    (user_param->machine == SERVER || user_param->duplex))
		directions |= QP_HIST_RX;

	if (!directions) {
		fprintf(stderr, "QP histogram: no local completion stream on "
			"this endpoint\n");
		return SUCCESS;
	}
	if (CPU_COUNT(&user_param->cpu_affinity) == 1 &&
	    (user_param->qp_histogram_core < 0 ||
	     CPU_ISSET(user_param->qp_histogram_core,
		       &user_param->cpu_affinity)))
		fprintf(stderr, "WARNING: QP histogram reporter shares the "
			"only pinned data-plane CPU\n");

	meta = calloc(user_param->num_of_qps, sizeof(*meta));
	if (!meta)
		return FAILURE;

	for (i = 0; i < user_param->num_of_qps; i++) {
		if (!ctx->qp[i]) {
			fprintf(stderr,
				"QP histogram: QP %d is not initialized\n", i);
			free(meta);
			return FAILURE;
		}
		meta[i].global_qp_id = i;
		meta[i].local_qp_index = i;
		meta[i].hardware_qpn = ctx->qp[i]->qp_num;
		meta[i].port_id = user_param->dualport == ON &&
			user_param->port_by_qp[i] ?
			user_param->ib_port2 : user_param->ib_port;
	}

	memset(&config, 0, sizeof(config));
	config.enabled = ON;
	config.interval_ms = user_param->qp_histogram_interval_ms;
	config.reporter_cpu = user_param->qp_histogram_core;
	config.full_output = user_param->qp_histogram_full;
	config.report_gbits = user_param->report_fmt == GBS;
	config.message_size = user_param->size;
	config.output_file = user_param->qp_histogram_file;

	rc = qp_hist_create(&ctx->qp_hist, &config, meta,
			    user_param->num_of_qps, directions,
			    user_param->cq_mod);
	free(meta);
	if (rc) {
		fprintf(stderr, "QP histogram: failed to initialize runtime\n");
		return FAILURE;
	}

	return SUCCESS;
}

static __always_inline void qp_hist_sync_duration(
	struct pingpong_context *ctx,
	struct perftest_parameters *user_param)
{
	if (!qp_hist_enabled(ctx))
		return;

	if (user_param->state == SAMPLE_STATE) {
		if (!qp_hist_is_started(ctx->qp_hist))
			qp_hist_sample_start(ctx->qp_hist,
					     qp_hist_monotonic_ns());
		qp_hist_maybe_rotate(ctx->qp_hist);
	} else if (qp_hist_is_started(ctx->qp_hist)) {
		qp_hist_sample_stop(ctx->qp_hist, qp_hist_monotonic_ns());
	}
}

static int qp_hist_wc_qp_index(struct pingpong_context *ctx,
			       struct perftest_parameters *user_param,
			       const struct ibv_wc *wc)
{
	if (!user_param->use_srq)
		return (int)get_wr_id_qp_index(wc->wr_id);

	return qp_hist_qp_index_by_qpn(ctx->qp_hist, wc->qp_num);
}

static void qp_hist_abort_unknown_srq_qpn(
	struct pingpong_context *ctx,
	const struct perftest_parameters *user_param,
	const struct ibv_wc *wc)
{
	struct qp_hist_abort_info info = {
		.reason = QP_HIST_ABORT_UNKNOWN_SRQ_QPN,
		.cqe_qpn = wc->qp_num,
		.wc_opcode = wc->opcode,
		.wc_status = wc->status,
		.wr_id = wc->wr_id,
		.local_qp_count = user_param->num_of_qps,
		.wc_status_name = ibv_wc_status_str(wc->status),
	};

	qp_hist_abort(ctx->qp_hist, &info);
}

static inline void record_tx(struct pingpong_context *ctx,
			     struct perftest_parameters *params,
			     int qp, int count)
{
	if (!qp_hist_enabled(ctx) || params->state != SAMPLE_STATE)
		return;
	if (!qp_hist_is_started(ctx->qp_hist))
		qp_hist_sync_duration(ctx, params);
	qp_hist_add(ctx->qp_hist, QP_HIST_TX, qp, count);
}

static inline int record_rx(struct pingpong_context *ctx,
			    struct perftest_parameters *params,
			    const struct ibv_wc *wc)
{
	int qp;

	if (!qp_hist_enabled(ctx))
		return SUCCESS;
	if (!qp_hist_is_started(ctx->qp_hist))
		qp_hist_sync_duration(ctx, params);
	qp = qp_hist_wc_qp_index(ctx, params, wc);
	if (qp < 0) {
		qp_hist_abort_unknown_srq_qpn(ctx, params, wc);
		return FAILURE;
	}
	qp_hist_add(ctx->qp_hist, QP_HIST_RX, qp, 1);
	return SUCCESS;
}

static inline void record_credit(struct pingpong_context *ctx,
				    struct perftest_parameters *params,
				    const struct ibv_wc *wc)
{
	record_tx(ctx, params, get_wr_id_qp_index(wc->wr_id), params->cq_mod);
}

/******************************************************************************
 * Beginning
 ******************************************************************************/

#ifdef HAVE_AES_XTS
int set_valid_dek(char *dst, struct perftest_parameters *user_param)
{
	char * line = NULL;
	size_t len = 0;
	ssize_t read;
	int index = 0;
	char* eptr;
	char* execute = NULL;
	int i;
	int size;

	const char file_name_letters[] = "abcdefghijklmnopqrstuvwxyz1234567890";
	char file_path[AES_XTS_DEK_FILE_NAME_SIZE];
	int file_letters_size = sizeof(file_name_letters)-1;
	FILE* dek_file = NULL;

	srand (time (NULL));

	sprintf(file_path, "/tmp/");

	/* + 5 because we begin to randomize after folder path /tmp/ */
	for(i = 5; i < AES_XTS_DEK_FILE_NAME_SIZE - 1; i++) {
		file_path[i] = file_name_letters[rand() % file_letters_size];
	}

	/* + 1 for the '\0' at the end of the char array*/
	size = strlen(user_param->data_enc_key_app_path) + 1
		+ strlen(user_param->kek_path) + 1 + strlen(file_path) + 1;

	ALLOCATE(execute, char, size);

	strcpy(execute, user_param->data_enc_key_app_path);
	strcat(execute, " ");
	strcat(execute, user_param->kek_path);
	strcat(execute, " ");
	strcat(execute, file_path);

	if(system(execute)) {
		fprintf(stderr, "Execution of %s has failed\n", execute);
		free(execute);
		return FAILURE;
	}

	free(execute);

	dek_file = fopen(file_path, "r");

	if(dek_file == NULL) {
		fprintf(stderr, "Can not open the data_encryption_key file\n");
		return FAILURE;
	}

	while((read = getline(&line, &len, dek_file)) != -1) {

		if(index >= AES_XTS_DEK_SIZE) {
			fprintf(stderr, "Invalid data_encryption_key file\n");
			fclose(dek_file);
			remove(file_path);
			return FAILURE;
		}

		dst[index] = strtol(line, &eptr, 16);
		index++;
	}

	fclose(dek_file);

	remove(file_path);

	return 0;
}

int set_valid_cred(char *dst, struct perftest_parameters *user_param)
{
	char valid_credential[48];
	char * line = NULL;
	size_t len = 0;
	ssize_t read;
	char* eptr;
	int index = 0;
	FILE* cred = NULL;

	cred = fopen(user_param->credentials_path, "r");

	if(cred == NULL) {
		fprintf(stderr, "Can not open the credentials file\n");
		return FAILURE;
	}

	while((read = getline(&line, &len, cred)) != -1) {

		if(index >= AES_XTS_CREDENTIALS_SIZE) {
			fprintf(stderr, "Invalid credentials file\n");
			fclose(cred);
			return FAILURE;
		}

		valid_credential[index] = strtol(line, &eptr, 16);
		index++;
	}

	fclose(cred);

	//coverity[uninit_use_in_call]
	memcpy(dst, valid_credential, sizeof(valid_credential));

	return 0;
}
#endif

#ifdef HAVE_SIG_OFFLOAD
static void set_sig_domain(struct pingpong_context *ctx){
	memset(ctx->t10dif_sig, 0, sizeof(struct mlx5dv_sig_t10dif));
	ctx->t10dif_sig->bg_type = MLX5DV_SIG_T10DIF_CRC;
	ctx->t10dif_sig->bg = 0xffff;
	ctx->t10dif_sig->app_tag = 0x5678;
	ctx->t10dif_sig->ref_tag = 0xabcdef90;
	ctx->t10dif_sig->flags = MLX5DV_SIG_T10DIF_FLAG_REF_REMAP |
		     MLX5DV_SIG_T10DIF_FLAG_APP_ESCAPE;

	memset(ctx->domain, 0, sizeof(struct mlx5dv_sig_block_domain));
	ctx->domain->sig.dif = ctx->t10dif_sig;
	ctx->domain->sig_type = MLX5DV_SIG_TYPE_T10DIF;
	ctx->domain->block_size = MLX5DV_BLOCK_SIZE_512;
}

#endif

static uint32_t perftest_rand(uint32_t *state) {
    uint32_t x = *state;
    *state = x * 747796405 + 2891336453;
    uint32_t word = ((x >> ((x >> 28) + 4)) ^ x) * 277803737;
    return (word >> 22) ^ word;
}

// Proper initialization the rand algorithm
static uint32_t init_perftest_rand_state() {
    uint32_t seed;

    FILE* f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&seed, sizeof(seed), 1, f) == 1) {
            fclose(f);
            return seed;
        }
        fclose(f);
    }

    seed = (uint32_t)time(NULL);
    seed ^= (uint32_t)getpid();
    seed ^= (uint32_t)clock();

    return seed;
}

// cppcheck-suppress constParameter
static int next_word_string(char* input, char* output, int from_index)
{
	int i = from_index;
	int j = 0;

	while (input[i] != ' ') {
		output[j] = input[i];
		j++; i++;
	}

	output[j]=0;
	return i+1;
}

static int get_n_word_string(char *input, char *output,int from_index, int iters)
{
	for (;iters > 0; iters--) {
		from_index = next_word_string(input,output,from_index);
	}

	return from_index;
}
static void compress_spaces(char *str, char *dst)
{
	for (; *str; ++str) {
		*dst++ = *str;

		if (isspace(*str)) {
			do ++str;

			while (isspace(*str));

			--str;
		}
	}

	*dst = 0;
}

static void get_cpu_stats(struct perftest_parameters *duration_param,int stat_index)
{
	char* file_name = CPU_UTILITY;
	FILE *fp;
	fp = fopen(file_name, "r");

	if (fp != NULL) {
		char line[100];
		if (fgets(line,100,fp) != NULL) {
			char tmp[100];
			int index=0;
			compress_spaces(line,line);
			index=get_n_word_string(line,tmp,index,2); /* skip first word */
			duration_param->cpu_util_data.ustat[stat_index-1] = atoll(tmp);

			get_n_word_string(line,tmp,index,3); /* skip 2 stats */
			duration_param->cpu_util_data.idle[stat_index-1] = atoll(tmp);

		}
		fclose(fp);
	}
}

/* _new_post_send.
 *
 * Description :
 *
 * Does efficient posting of work to a send
 * queue using function calls instead of the struct based *ibv_post_send()*
 * scheme. Inline is used to make sure that switch would be decided on
 * compile time.
 *
 * Parameters :
 *
 *	ctx             - Test Context.
 *	user_param      - user_parameters struct for this test.
 *	inl             - use inline or not.
 *	index           - qp index.
 *	qpt             - qp type.
 *	op              - RDMA operation code.
 *	connection_type - Type of the connection.
 *	enc             - use encryption/decryption or not.
 *
 * Return Value : int.
 *
 */
#ifdef HAVE_IBV_WR_API
static inline int _new_post_send(struct pingpong_context *ctx,
	struct perftest_parameters *user_param, int inl, int index,
	enum ibv_qp_type qpt, enum ibv_wr_opcode op, int connection_type, int enc)
	__attribute__((always_inline));
static inline int _new_post_send(struct pingpong_context *ctx,
	struct perftest_parameters *user_param, int inl, int index,
	enum ibv_qp_type qpt, enum ibv_wr_opcode op, int connection_type, int enc)
{
	int rc;
	int wr_index = index * user_param->post_list;
	struct ibv_send_wr *wr = &ctx->wr[wr_index];

#ifdef HAVE_AES_XTS
	if(enc) {
		int i;
		struct ibv_sge sgl;
		struct mlx5dv_mkey_conf_attr mkey_attr = {};
		struct mlx5dv_crypto_attr crypto_attr = {};

		ibv_wr_start(ctx->qpx[index]);

		ctx->qpx[index]->wr_flags = IBV_SEND_INLINE;
		crypto_attr.crypto_standard = MLX5DV_CRYPTO_STANDARD_AES_XTS;
		sgl.addr = (uintptr_t)ctx->mr[index]->addr;
		sgl.lkey = ctx->mr[index]->lkey;
		sgl.length = user_param->buff_size;

		mlx5dv_wr_mkey_configure(ctx->dv_qp[index], ctx->mkey[index], 3, &mkey_attr);
		mlx5dv_wr_set_mkey_access_flags(ctx->dv_qp[index], IBV_ACCESS_REMOTE_READ |
                              IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_LOCAL_WRITE);
		mlx5dv_wr_set_mkey_layout_list(ctx->dv_qp[index], 1, &sgl);

		if(user_param->sig_before) {
			crypto_attr.signature_crypto_order = MLX5DV_SIGNATURE_CRYPTO_ORDER_SIGNATURE_BEFORE_CRYPTO_ON_TX;
		}
		else {
			crypto_attr.signature_crypto_order = MLX5DV_SIGNATURE_CRYPTO_ORDER_SIGNATURE_AFTER_CRYPTO_ON_TX;
		}

		if(user_param->encrypt_on_tx) {
			crypto_attr.encrypt_on_tx = true;
		}
		else {
			crypto_attr.encrypt_on_tx = false;
		}

		for(i=0; i < AES_XTS_TWEAK_SIZE; i++) {
			crypto_attr.initial_tweak[i] = i;
		}

		for(i=0; i < AES_XTS_KEYTAG_SIZE; i++) {
			crypto_attr.keytag[i] = 0;
		}

		crypto_attr.data_unit_size = user_param->aes_block_size;
		crypto_attr.dek = ctx->dek[(ctx->dek_number%user_param->data_enc_keys_number)];
		ctx->dek_number++;

		mlx5dv_wr_set_mkey_crypto(ctx->dv_qp[index], &crypto_attr);
		ibv_wr_complete(ctx->qpx[index]);
	}
#endif

#ifdef HAVE_SIG_OFFLOAD
	if (user_param->sig_offload){
		struct mlx5dv_sig_block_attr sig_attr = {
			.mem = NULL,
			.wire = ctx->domain,
			.check_mask = MLX5DV_SIG_MASK_T10DIF_GUARD |
						MLX5DV_SIG_MASK_T10DIF_APPTAG |
						MLX5DV_SIG_MASK_T10DIF_REFTAG
		};

		struct mlx5dv_mkey_conf_attr conf_attr = {};
		uint32_t access_flags = IBV_ACCESS_LOCAL_WRITE |
					IBV_ACCESS_REMOTE_READ |
					IBV_ACCESS_REMOTE_WRITE;
		struct ibv_sge sgl;

		ibv_wr_start(ctx->qpx[index]);
		ctx->qpx[index]->wr_flags = IBV_SEND_INLINE;

		mlx5dv_wr_mkey_configure(ctx->dv_qp[index], ctx->mkey[index], 3, &conf_attr);
		mlx5dv_wr_set_mkey_access_flags(ctx->dv_qp[index], access_flags);

		sgl.addr = (uintptr_t)ctx->mr[index]->addr;
		sgl.lkey = ctx->mr[index]->lkey;
		sgl.length = user_param->buff_size;

		mlx5dv_wr_set_mkey_layout_list(ctx->dv_qp[index], 1, &sgl);

		mlx5dv_wr_set_mkey_sig_block(ctx->dv_qp[index], &sig_attr);

		if(ibv_wr_complete(ctx->qpx[index])) {
			fprintf(stderr, "MKEY T10DIF configuration failed: ibv_wr_complete failed.\n");
			return -1;
		}
	}
#endif

	ibv_wr_start(ctx->qpx[index]);
	while (wr)
	{
		ctx->qpx[index]->wr_id = wr->wr_id;
		ctx->qpx[index]->wr_flags = wr->send_flags;

		switch (wr->opcode)
		{
		case IBV_WR_SEND:
			ibv_wr_send(ctx->qpx[index]);
			break;
		case IBV_WR_SEND_WITH_IMM:
			ibv_wr_send_imm(
				ctx->qpx[index], wr->imm_data);
			break;
		case IBV_WR_RDMA_WRITE:
			ibv_wr_rdma_write(
				ctx->qpx[index],
				wr->wr.rdma.rkey,
				wr->wr.rdma.remote_addr);
			break;
		case IBV_WR_RDMA_WRITE_WITH_IMM:
			ibv_wr_rdma_write_imm(
				ctx->qpx[index],
				wr->wr.rdma.rkey,
				wr->wr.rdma.remote_addr,
				wr->imm_data);
			break;
		case IBV_WR_RDMA_READ:
			ibv_wr_rdma_read(
				ctx->qpx[index],
				wr->wr.rdma.rkey,
				wr->wr.rdma.remote_addr);
			break;
		case IBV_WR_ATOMIC_FETCH_AND_ADD:
			ibv_wr_atomic_fetch_add(
				ctx->qpx[index],
				wr->wr.atomic.rkey,
				wr->wr.atomic.remote_addr,
				wr->wr.atomic.compare_add);
			break;
		case IBV_WR_ATOMIC_CMP_AND_SWP:
			ibv_wr_atomic_cmp_swp(
				ctx->qpx[index],
				wr->wr.atomic.rkey,
				wr->wr.atomic.remote_addr,
				wr->wr.atomic.compare_add,
				wr->wr.atomic.swap);
			break;
		default:
			fprintf(stderr, "Post send failed: unknown operation code.\n");
		}
		#ifdef HAVE_MLX5DV
		if (qpt == IBV_QPT_DRIVER && connection_type == DC)
		{
			#ifdef HAVE_DCS
			mlx5dv_wr_set_dc_addr_stream(
				ctx->dv_qp[index],
				ctx->ah[index],
				ctx->r_dctn[index],
				DC_KEY,
				ctx->dci_stream_id[index]);
			ctx->dci_stream_id[index] = (ctx->dci_stream_id[index] + 1) & (0xffffffff >> (32 - (user_param->log_active_dci_streams)));
			#else
			mlx5dv_wr_set_dc_addr(
				ctx->dv_qp[index],
				ctx->ah[index],
				ctx->r_dctn[index],
				DC_KEY);
			#endif
		}
		else
		#endif
		if (qpt == IBV_QPT_UD) {
			ibv_wr_set_ud_addr(
				ctx->qpx[index],
				wr->wr.ud.ah,
				wr->wr.ud.remote_qpn,
				wr->wr.ud.remote_qkey);
		} else if (qpt == IBV_QPT_DRIVER && connection_type == SRD) {
			ibv_wr_set_ud_addr(
				ctx->qpx[index],
				ctx->ah[index],
				ctx->rem_qpn[index],
				DEF_QKEY);
		}

		#ifdef HAVE_XRCD
		else if (qpt == IBV_QPT_XRC_SEND)
		{
			ibv_wr_set_xrc_srqn(
				ctx->qpx[index],
				wr->qp_type.xrc.remote_srqn);
		}
		#endif

		if (inl)
		{
			ibv_wr_set_inline_data(
				ctx->qpx[index],
				(void*) wr->sg_list->addr,
				user_param->size);
		}
		else
		{
			#ifdef HAVE_AES_XTS
			if(enc) {
				ctx->qpx[index]->wr_flags = ctx->qpx[index]->wr_flags | IBV_SEND_SIGNALED;
				ibv_wr_set_sge(ctx->qpx[index],
					ctx->mkey[index]->lkey,
					(uintptr_t)0,
					user_param->size);
			}
			else
			#endif
			ibv_wr_set_sge(
				ctx->qpx[index],
				wr->sg_list->lkey,
				wr->sg_list->addr,
				wr->sg_list->length);
		}
		wr = wr->next;
	}
	rc = ibv_wr_complete(ctx->qpx[index]);

	return rc;
}

/* new_post_send_*.
 *
 * Description :
 *
 * Calls _new_post_send to do posting of work to a send
 * queue using function calls instead of the struct based *ibv_post_send()*
 * scheme. We need a lot of functions for each combination to make sure the
 * condition in _new_post_send is decided in compile-time.
 *
 * Parameters :
 *
 *	ctx         - Test Context.
 *	index       - qp index.
 *	user_param  - user_parameters struct for this test.
 *
 * Return Value : int.
 *
 */
static int new_post_write_sge_dc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_DRIVER, opcode_verbs_array[user_param->verb], DC, 0);
}

static int new_post_write_inl_dc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_DRIVER, opcode_verbs_array[user_param->verb], DC, 0);
}

static int new_post_read_sge_dc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_DRIVER, IBV_WR_RDMA_READ, DC, 0);
}

static int new_post_send_sge_dc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_DRIVER, opcode_verbs_array[user_param->verb], DC, 0);
}

static int new_post_send_inl_dc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_DRIVER, opcode_verbs_array[user_param->verb], DC, 0);
}

static int new_post_atomic_fa_sge_dc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_DRIVER, IBV_WR_ATOMIC_FETCH_AND_ADD, DC, 0);
}

static int new_post_atomic_cs_sge_dc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_DRIVER, IBV_WR_ATOMIC_CMP_AND_SWP, DC, 0);
}

static int new_post_send_sge_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_RC, opcode_verbs_array[user_param->verb], RC, 0);
}

static int new_post_send_sge_enc_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_RC, opcode_verbs_array[user_param->verb], RC, 1);
}

static int new_post_send_inl_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_RC, opcode_verbs_array[user_param->verb], RC, 0);
}

static int new_post_write_sge_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_RC, opcode_verbs_array[user_param->verb], RC, 0);
}

static int new_post_write_sge_enc_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_RC, opcode_verbs_array[user_param->verb], RC, 1);
}

static int new_post_write_inl_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_RC, opcode_verbs_array[user_param->verb], RC, 0);
}

static int new_post_read_sge_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_RC, IBV_WR_RDMA_READ, RC, 0);
}

static int new_post_read_sge_enc_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_RC, IBV_WR_RDMA_READ, RC, 1);
}

static int new_post_atomic_fa_sge_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_RC, IBV_WR_ATOMIC_FETCH_AND_ADD, RC, 0);
}

static int new_post_atomic_cs_sge_rc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_RC, IBV_WR_ATOMIC_CMP_AND_SWP, RC, 0);
}

static int new_post_send_sge_ud(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_UD, opcode_verbs_array[user_param->verb], UD, 0);
}

static int new_post_send_inl_ud(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_UD, opcode_verbs_array[user_param->verb], UD, 0);
}

static int new_post_send_sge_uc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_UC, opcode_verbs_array[user_param->verb], UC, 0);
}

static int new_post_send_inl_uc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_UC, opcode_verbs_array[user_param->verb], UC, 0);
}

static int new_post_write_sge_uc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_UC, opcode_verbs_array[user_param->verb], UC, 0);
}

static int new_post_write_inl_uc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_UC, opcode_verbs_array[user_param->verb], UC, 0);
}

static int new_post_send_sge_srd(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_DRIVER, opcode_verbs_array[user_param->verb], SRD, 0);
}

static int new_post_send_inl_srd(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_DRIVER, opcode_verbs_array[user_param->verb], SRD, 0);
}

static int new_post_read_sge_srd(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_DRIVER, IBV_WR_RDMA_READ, SRD, 0);
}

static int new_post_write_sge_srd(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_DRIVER, opcode_verbs_array[user_param->verb], SRD, 0);
}

static int new_post_write_inl_srd(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
       return _new_post_send(ctx, user_param, 1, index, IBV_QPT_DRIVER, opcode_verbs_array[user_param->verb], SRD, 0);
}

#ifdef HAVE_XRCD
static int new_post_send_sge_xrc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_XRC_SEND, opcode_verbs_array[user_param->verb], XRC, 0);
}

static int new_post_send_inl_xrc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_XRC_SEND, opcode_verbs_array[user_param->verb], XRC, 0);
}

static int new_post_write_sge_xrc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_XRC_SEND, opcode_verbs_array[user_param->verb], XRC, 0);
}

static int new_post_write_inl_xrc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 1, index, IBV_QPT_XRC_SEND, opcode_verbs_array[user_param->verb], XRC, 0);
}

static int new_post_read_sge_xrc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_XRC_SEND, IBV_WR_RDMA_READ, XRC, 0);
}

static int new_post_atomic_fa_sge_xrc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_XRC_SEND, IBV_WR_ATOMIC_FETCH_AND_ADD, XRC, 0);
}

static int new_post_atomic_cs_sge_xrc(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	return _new_post_send(ctx, user_param, 0, index, IBV_QPT_XRC_SEND, IBV_WR_ATOMIC_CMP_AND_SWP, XRC, 0);
}
#endif
#endif

/* post_send_method.
 *
 * Description :
 *
 * Does posting of work to a send queue.
 *
 * Parameters :
 *
 *	ctx         - Test Context.
 *	index       - qp index.
 *	user_param  - user_parameters struct for this test.
 *
 * Return Value : int.
 *
 */
static inline int post_send_method(struct pingpong_context *ctx, int index,
	struct perftest_parameters *user_param)
{
	#ifdef HAVE_IBV_WR_API
	if (!user_param->use_old_post_send)
		return (*ctx->new_post_send_work_request_func_pointer)(ctx, index, user_param);
	#endif
	struct ibv_send_wr 	*bad_wr = NULL;
	return ibv_post_send(ctx->qp[index], &ctx->wr[index*user_param->post_list], &bad_wr);

}

#ifdef HAVE_XRCD
/******************************************************************************
 *
 ******************************************************************************/
static int ctx_xrcd_create(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	char *tmp_file_name;
	struct ibv_xrcd_init_attr xrcd_init_attr;

	memset(&xrcd_init_attr , 0 , sizeof xrcd_init_attr);

	tmp_file_name = (user_param->machine == SERVER) ? SERVER_FD : CLIENT_FD;

	ctx->fd = open(tmp_file_name, O_RDONLY | O_CREAT, S_IRUSR | S_IRGRP);
	if (ctx->fd < 0) {
		fprintf(stderr,"Error opening file %s errno: %s\n", tmp_file_name,strerror(errno));
		return FAILURE;
	}

	xrcd_init_attr.comp_mask = IBV_XRCD_INIT_ATTR_FD | IBV_XRCD_INIT_ATTR_OFLAGS;
	xrcd_init_attr.fd = ctx->fd;
	xrcd_init_attr.oflags = O_CREAT ;

	ctx->xrc_domain = ibv_open_xrcd(ctx->context,&xrcd_init_attr);
	if (ctx->xrc_domain == NULL) {
		fprintf(stderr,"Error opening XRC domain\n");
		close(ctx->fd);
		return FAILURE;
	}
	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
static int ctx_xrc_srq_create(struct pingpong_context *ctx,
			      struct perftest_parameters *user_param)
{
	struct ibv_srq_init_attr_ex srq_init_attr;

	memset(&srq_init_attr, 0, sizeof(srq_init_attr));

	srq_init_attr.attr.max_wr = user_param->rx_depth;
	srq_init_attr.attr.max_sge = 1;
	srq_init_attr.comp_mask = IBV_SRQ_INIT_ATTR_TYPE | IBV_SRQ_INIT_ATTR_XRCD | IBV_SRQ_INIT_ATTR_CQ | IBV_SRQ_INIT_ATTR_PD;
	srq_init_attr.srq_type = IBV_SRQT_XRC;
	srq_init_attr.xrcd = ctx->xrc_domain;

	if (has_recv_comp(user_param->verb))
		srq_init_attr.cq = ctx->recv_cq;
	else
		srq_init_attr.cq = ctx->send_cq;

	srq_init_attr.pd = ctx->pad;

	ctx->srq = ibv_create_srq_ex(ctx->context, &srq_init_attr);
	if (ctx->srq == NULL) {
		fprintf(stderr, "Couldn't open XRC SRQ\n");
		return FAILURE;
	}

	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
static struct ibv_qp *ctx_xrc_qp_create(struct pingpong_context *ctx,
					struct perftest_parameters *user_param,
					int qp_index)
{
	struct ibv_qp* qp = NULL;
	int num_of_qps = user_param->num_of_qps / 2;

	#ifdef HAVE_IBV_WR_API
	enum ibv_wr_opcode opcode;
	#endif

	struct ibv_qp_init_attr_ex qp_init_attr;

	memset(&qp_init_attr, 0, sizeof(qp_init_attr));

	if ( (!(user_param->duplex || user_param->tst == LAT) && (user_param->machine == SERVER) )
			|| ((user_param->duplex || user_param->tst == LAT) && (qp_index >= num_of_qps))) {
		qp_init_attr.qp_type = IBV_QPT_XRC_RECV;
		qp_init_attr.comp_mask = IBV_QP_INIT_ATTR_XRCD;
		qp_init_attr.xrcd = ctx->xrc_domain;
		qp_init_attr.cap.max_recv_wr  = user_param->rx_depth;
		qp_init_attr.cap.max_recv_sge = 1;
		qp_init_attr.cap.max_inline_data = user_param->inline_size;

	} else {
		qp_init_attr.qp_type = IBV_QPT_XRC_SEND;
		qp_init_attr.send_cq = ctx->send_cq;
		qp_init_attr.cap.max_send_wr = user_param->tx_depth;
		qp_init_attr.cap.max_send_sge = 1;
		qp_init_attr.comp_mask = IBV_QP_INIT_ATTR_PD;
		qp_init_attr.pd = ctx->pad;

		#ifdef HAVE_IBV_WR_API
		if (!user_param->use_old_post_send)
			qp_init_attr.comp_mask |= IBV_QP_INIT_ATTR_SEND_OPS_FLAGS;
		#endif
		qp_init_attr.cap.max_inline_data = user_param->inline_size;
	}

	#ifdef HAVE_IBV_WR_API
	if (!user_param->use_old_post_send)
	{
		if (user_param->verb == ATOMIC)
		{
			opcode = opcode_atomic_array[user_param->atomicType];
			if (opcode == IBV_WR_ATOMIC_FETCH_AND_ADD)
				qp_init_attr.send_ops_flags |= IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD;
			else if (opcode == IBV_WR_ATOMIC_CMP_AND_SWP)
				qp_init_attr.send_ops_flags |= IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP;
		}
		else
		{
			opcode = opcode_verbs_array[user_param->verb];
			if (opcode == IBV_WR_SEND)
				qp_init_attr.send_ops_flags |= IBV_QP_EX_WITH_SEND;
			else if (opcode == IBV_WR_SEND_WITH_IMM)
				qp_init_attr.send_ops_flags |= IBV_QP_EX_WITH_SEND_WITH_IMM;
			else if (opcode == IBV_WR_RDMA_WRITE)
				qp_init_attr.send_ops_flags |= IBV_QP_EX_WITH_RDMA_WRITE;
			else if (opcode == IBV_WR_RDMA_WRITE_WITH_IMM)
				qp_init_attr.send_ops_flags |= IBV_QP_EX_WITH_RDMA_WRITE_WITH_IMM;
			else if (opcode == IBV_WR_RDMA_READ)
				qp_init_attr.send_ops_flags |= IBV_QP_EX_WITH_RDMA_READ;
		}
	}
	#endif

	qp = ibv_create_qp_ex(ctx->context, &qp_init_attr);

	return qp;
}
#endif

/******************************************************************************
 *
 ******************************************************************************/
int check_add_port(char **service,int port,
		const char *servername,
		struct addrinfo *hints,
		struct addrinfo **res)
{
	int number;

	if (asprintf(service,"%d", port) < 0) {
		return FAILURE;
	}

	number = getaddrinfo(servername,*service,hints,res);

	free(*service);

	if (number < 0) {
		fprintf(stderr, "%s for ai_family: %x service: %s port: %d\n",
				gai_strerror(number), hints->ai_family, servername, port);
		return FAILURE;
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
int sockaddr_set_port(struct sockaddr *sin,int port)
{
	switch (sin->sa_family) {
	case AF_INET:  ((struct sockaddr_in*) sin)->sin_port = htons(port);
		break;
	case AF_INET6:  ((struct sockaddr_in6*) sin)->sin6_port = htons(port);
		break;
	default:
		fprintf(stderr, "ai_family: %x is not yet supported\n", sin->sa_family);
		return FAILURE;
	}
	return SUCCESS;
}
/******************************************************************************
 *
 ******************************************************************************/
int create_rdma_resources(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int is_udp_ps = user_param->connection_type == UD || user_param->connection_type == RawEth;
	enum rdma_port_space port_space = (is_udp_ps) ? RDMA_PS_UDP : RDMA_PS_TCP;
	struct rdma_cm_id **cm_id = (user_param->machine == CLIENT) ? &ctx->cm_id : &ctx->cm_id_control;

	ctx->cm_channel = rdma_create_event_channel();
	if (ctx->cm_channel == NULL) {
		fprintf(stderr, " rdma_create_event_channel failed\n");
		return FAILURE;
	}

	if (rdma_create_id(ctx->cm_channel,cm_id,NULL,port_space)) {
		fprintf(stderr,"rdma_create_id failed\n");
		goto destroy_event_channel;
	}

	return SUCCESS;

destroy_event_channel:
	rdma_destroy_event_channel(ctx->cm_channel);
	return FAILURE;

}

/******************************************************************************
 *
 ******************************************************************************/
int destroy_rdma_resources(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int ret;
	if (user_param->machine == CLIENT) {
		ret = rdma_destroy_id(ctx->cm_id);
	} else {
		ret = rdma_destroy_id(ctx->cm_id_control);
	}
	rdma_destroy_event_channel(ctx->cm_channel);
	return ret;
}

/******************************************************************************
 *
 ******************************************************************************/
struct ibv_device* ctx_find_dev(char **ib_devname)
{
	int num_of_device;
	struct ibv_device **dev_list;
	struct ibv_device *ib_dev = NULL;

	dev_list = ibv_get_device_list(&num_of_device);

	//coverity[uninit_use]
	if (num_of_device <= 0) {
		fprintf(stderr," Did not detect devices \n");
		fprintf(stderr," If device exists, check if driver is up\n");
		return NULL;
	}

	if (!ib_devname) {
		fprintf(stderr," Internal error, existing.\n");
		return NULL;
	}

	if (!*ib_devname) {
		ib_dev = dev_list[0];
		if (!ib_dev) {
			fprintf(stderr, "No IB devices found\n");
			exit (1);
		}
	} else {
		for (; (ib_dev = *dev_list); ++dev_list)
			if (!strcmp(ibv_get_device_name(ib_dev), *ib_devname))
				break;
		if (!ib_dev) {
			fprintf(stderr, "IB device %s not found\n", *ib_devname);
			return NULL;
		}
	}

	GET_STRING(*ib_devname, ibv_get_device_name(ib_dev));
	return ib_dev;
}

/******************************************************************************
 *
 ******************************************************************************/
static int get_cpu_numa_node(int cpu) {

	DIR *dir;
	struct dirent *entry;
	char path[256];
	int node;

	snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", cpu);
	dir = opendir(path);
	if (!dir)
		return -1;

	while ((entry = readdir(dir)) != NULL) {
		if (sscanf(entry->d_name, "node%d", &node) == 1) {
			closedir(dir);
			return node;
		}
	}
	closedir(dir);
	return -1;
}

/******************************************************************************
 *
 ******************************************************************************/
static int get_device_numa_node(const char *dev_path)
{
	char path[256];
	FILE *f;
	int numa_node = -1;

	if (!dev_path || !dev_path[0])
		return -1;

	snprintf(path, sizeof(path), "%s/device/numa_node", dev_path);

	f = fopen(path, "r");
	if (!f)
		return -1;

	if (fscanf(f, "%d", &numa_node) != 1)
		numa_node = -1;
	fclose(f);

	return (numa_node >= 0) ? numa_node : -1;
}

/******************************************************************************
 *
 ******************************************************************************/
static int run_on_node(int node, struct perftest_parameters *user_param)
{
	int ret = 0;

	if (p_numa_run_on_node(node))
		return FAILURE;

	struct bitmask *to_nodes = p_numa_allocate_nodemask();
	if (!to_nodes) {
		if (user_param->output == FULL_VERBOSITY) {
			fprintf(stderr, "Warning: Bound to node %d but could not set memory policy\n", node);
		}
		return SUCCESS;
	}
	p_numa_bitmask_setbit(to_nodes, node);

	// Force future allocations onto the target node.
	p_numa_set_membind(to_nodes);

	// Migrate already-allocated pages to the target node.
	ret = p_numa_migrate_pages(0, *p_numa_all_nodes, to_nodes);
	p_numa_bitmask_free(to_nodes);

	if (ret < 0 && user_param->output == FULL_VERBOSITY) {
		fprintf(stderr, "Warning: Failed to migrate memory to node %d\n", node);
	} else if (ret > 0 && user_param->output == FULL_VERBOSITY) {
		fprintf(stderr, "Warning: %d pages could not be migrated to node %d\n", ret, node);
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
int set_process_affinity(const char *dev_path, struct perftest_parameters *user_param)
{
	if (CPU_COUNT(&user_param->cpu_affinity) > 0) {
		if (sched_setaffinity(0, sizeof(cpu_set_t), &user_param->cpu_affinity)) {
			fprintf(stderr, "Failed to set CPU affinity\n");
			return FAILURE;
		}

	} else if (!user_param->disable_numa) {

		if (load_numa_library() || p_numa_available() < 0) {
			if (user_param->numa_node >= 0) {  // User requested a specific NUMA node.
				fprintf(stderr, "NUMA support is not available\n");
				return FAILURE;
			}

		} else if (user_param->numa_node >= 0) {
			int max_node = p_numa_max_node();
			if (user_param->numa_node > max_node) {
				fprintf(stderr, "NUMA node %d is out of range (0-%d)\n",
					user_param->numa_node, max_node);
				return FAILURE;
			}

			if (run_on_node(user_param->numa_node, user_param)) {
				fprintf(stderr, "Failed to bind to NUMA node %d\n", user_param->numa_node);
				return FAILURE;
			}

		} else {  // Auto-detect the NUMA node of the device.
			int node = get_device_numa_node(dev_path);
			if (node >= 0 && run_on_node(node, user_param) && user_param->output == FULL_VERBOSITY)
				fprintf(stderr, "Warning: Continuing without NUMA binding\n");
		}
	}

	user_param->numa_node = get_cpu_numa_node(sched_getcpu());
	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
struct ibv_context* ctx_open_device(struct ibv_device *ib_dev, struct perftest_parameters *user_param)
{
	struct ibv_context *context;

#ifdef HAVE_AES_XTS
	if(user_param->aes_xts){
		struct mlx5dv_crypto_login_attr login_attr = {};
		struct mlx5dv_context_attr attr = {};
		attr.flags = MLX5DV_CONTEXT_FLAGS_DEVX;

		if(set_valid_cred(login_attr.credential, user_param)){
			fprintf(stderr, "Couldn't set credentials\n");
			return NULL;
		}

		context = mlx5dv_open_device(ib_dev, &attr);

		if(!context){
			fprintf(stderr, "Couldn't get context for the device\n");
			return NULL;
		}

		int ret = mlx5dv_crypto_login(context, &login_attr);

		if (ret) {
			fprintf(stderr,"Couldn't login. err=%d.\n", ret);
			ibv_close_device(context);
			return NULL;
		}

		return context;
	}
#endif

	context = ibv_open_device(ib_dev);

	if (!context) {
		fprintf(stderr, " Couldn't get context for the device\n");
		return NULL;
	}

	return context;
}
/******************************************************************************
 *
 ******************************************************************************/
int alloc_ctx(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t tarr_size;
	int num_of_qps_factor;
	ctx->qp_hist = NULL;
	ctx->cache_line_size = user_param->cache_line_size;
	uint64_t sync_cycle_buffer;

	ALLOC(user_param->port_by_qp, uint64_t, user_param->num_of_qps);

	tarr_size = (user_param->noPeak) ? 1 : user_param->iters*user_param->num_of_qps;
	ALLOC(user_param->tposted, cycles_t, tarr_size);
	memset(user_param->tposted, 0, sizeof(cycles_t)*tarr_size);
	if ((user_param->tst == LAT || user_param->tst == FS_RATE) && user_param->test_type == DURATION)
		ALLOC(user_param->tcompleted, cycles_t, 1);

	ALLOC(ctx->qp, struct ibv_qp*, user_param->num_of_qps);
	memset(ctx->qp, 0, user_param->num_of_qps * sizeof (struct ibv_qp*));
	#ifdef HAVE_IBV_WR_API
	ALLOC(ctx->qpx, struct ibv_qp_ex*, user_param->num_of_qps);
	#ifdef HAVE_MLX5DV
	ALLOC(ctx->dv_qp, struct mlx5dv_qp_ex*, user_param->num_of_qps);
	ALLOC(ctx->mkey, struct mlx5dv_mkey*, user_param->num_of_qps);
	#endif
	ALLOC(ctx->r_dctn, uint32_t, user_param->num_of_qps);
	#ifdef HAVE_DCS
	ALLOC(ctx->dci_stream_id, uint32_t, user_param->num_of_qps);
	memset(ctx->dci_stream_id, 0, user_param->num_of_qps * sizeof (uint32_t));
	#endif
	#ifdef HAVE_AES_XTS
	ALLOC(ctx->dek, struct mlx5dv_dek*, user_param->data_enc_keys_number);
	#endif
	#ifdef HAVE_SIG_OFFLOAD
	ALLOC(ctx->domain, struct mlx5dv_sig_block_domain, 1);
	ALLOC(ctx->t10dif_sig, struct mlx5dv_sig_t10dif, 1);
	#endif
	#endif
	ALLOC(ctx->mr, struct ibv_mr*, user_param->num_of_qps);
	ALLOC(ctx->buf, void*, user_param->num_of_qps);
	if (user_param->use_mr_iova) {
		ALLOC(ctx->mr_addr_offset, uint64_t, user_param->num_of_qps);
		memset(ctx->mr_addr_offset, 0, user_param->num_of_qps * sizeof(uint64_t));
	}

	#ifdef HAVE_CC_UNPROTECTED_ALLOC
	if (user_param->use_cc_unprotected)
		ALLOC(ctx->ibv_buf, struct ibv_buf *, user_param->num_of_qps);
	#endif

	if ((user_param->tst == BW || user_param->tst == LAT_BY_BW) && (user_param->machine == CLIENT || user_param->duplex)) {

		ALLOC(user_param->tcompleted,cycles_t,tarr_size);
		memset(user_param->tcompleted, 0, sizeof(cycles_t)*tarr_size);
		ALLOC(ctx->my_addr,uint64_t,user_param->num_of_qps);
		ALLOC(ctx->rem_addr,uint64_t,user_param->num_of_qps);
		ALLOC(ctx->scnt,uint64_t,user_param->num_of_qps);
		ALLOC(ctx->ccnt,uint64_t,user_param->num_of_qps);
		memset(ctx->scnt, 0, user_param->num_of_qps * sizeof (uint64_t));
		memset(ctx->ccnt, 0, user_param->num_of_qps * sizeof (uint64_t));

	} else if ((user_param->tst == BW || user_param->tst == LAT_BY_BW)
		   && has_recv_comp(user_param->verb)
		   && user_param->machine == SERVER) {

		ALLOC(ctx->my_addr, uint64_t, user_param->num_of_qps);
		ALLOC(user_param->tcompleted, cycles_t, 1);
	} else if (user_param->tst == FS_RATE && user_param->test_type == ITERATIONS) {
		ALLOC(user_param->tcompleted, cycles_t, tarr_size);
		memset(user_param->tcompleted, 0, sizeof(cycles_t) * tarr_size);
	}

	if (user_param->machine == CLIENT || user_param->tst == LAT || user_param->duplex) {

		ALLOC(ctx->current_send_buffer_offset, int, user_param->num_of_qps);
		ALLOC(ctx->current_remote_recv_offset, int, user_param->num_of_qps);
		memset(ctx->current_send_buffer_offset, 0, sizeof(int) * user_param->num_of_qps);
		memset(ctx->current_remote_recv_offset, 0, sizeof(int) * user_param->num_of_qps);
		if (validation_is_async(user_param->data_validation)) {
			if (user_param->verb == READ) {
				/* READ: sge_list has one entry per recv_slot (validation_chunk_size * chunks_per_qp * num_qps) */
				ALLOC(ctx->sge_list, struct ibv_sge,
				      user_param->validation_chunk_size * user_param->validation_chunks_per_qp * user_param->num_of_qps);
				/* READ: atomic_sge_list has chunks_per_qp entries per QP (one per chunk) */
				ALLOC(ctx->atomic_sge_list, struct ibv_sge, user_param->num_of_qps * user_param->validation_chunks_per_qp);
			} else {
				/* WRITE: sge_list has 3 entries (one per pattern buffer) */
				ALLOC(ctx->sge_list, struct ibv_sge, 3);
				/* WRITE: atomic_sge_list has 1 entry per QP (trash area) */
				ALLOC(ctx->atomic_sge_list, struct ibv_sge, user_param->num_of_qps);
			}
			ALLOC(ctx->wr, struct ibv_send_wr, user_param->num_of_qps*2); // 2 WR lists for data validation - one for the data, one for atomic
		} else {
			ALLOC(ctx->sge_list, struct ibv_sge,user_param->num_of_qps * user_param->post_list);
			ALLOC(ctx->wr, struct ibv_send_wr, user_param->num_of_qps * user_param->post_list);
		}
		ALLOC(ctx->rem_qpn, uint32_t, user_param->num_of_qps);
		if (((user_param->verb == SEND || user_param->verb == SEND_IMM) && user_param->connection_type == UD) ||
				user_param->connection_type == DC || user_param->connection_type == SRD) {
			ALLOC(ctx->ah, struct ibv_ah*, user_param->num_of_qps);
		}
	} else if ((user_param->verb == READ || user_param->verb == WRITE || user_param->verb == WRITE_IMM) && user_param->connection_type == SRD) {
		ALLOC(ctx->ah, struct ibv_ah*, user_param->num_of_qps);
	}

	if (has_recv_comp(user_param->verb) && (user_param->tst == LAT || user_param->machine == SERVER || user_param->duplex)) {
		ALLOC(ctx->recv_sge_list, struct ibv_sge,
			 user_param->num_of_qps * user_param->recv_post_list);
		ALLOC(ctx->rwr, struct ibv_recv_wr,
			 user_param->num_of_qps * user_param->recv_post_list);
		ALLOC(ctx->rx_buffer_addr, uint64_t, user_param->num_of_qps);
	}

	if (user_param->mac_fwd == ON ) {
		ctx->cycle_buffer = user_param->size * user_param->rx_depth;
	} else if (validation_is_sync(user_param->data_validation)) {
		if (user_param->machine == CLIENT) {
			sync_cycle_buffer = (uint64_t)INC(user_param->size, ctx->cache_line_size) * user_param->post_list;
		} else {
			sync_cycle_buffer = (uint64_t)INC(SIZE(user_param->connection_type, user_param->size, 1),
							  ctx->cache_line_size) * user_param->recv_post_list;
			if (user_param->connection_type == UD) {
				sync_cycle_buffer += ctx->cache_line_size;
			}
		}

		if (sync_cycle_buffer > INT_MAX) {
			fprintf(stderr, " Synchronous data validation buffer too large: reduce the message size or the queue depth.\n");
			dealloc_ctx(ctx, user_param);
			return 1;
		}
		ctx->cycle_buffer = (int)sync_cycle_buffer;

		if (user_param->machine != CLIENT) {
			ALLOC(ctx->validation_buf, void*, user_param->num_of_qps);
		}
	} else {
		ctx->cycle_buffer = user_param->cycle_buffer;
	}

	ctx->size = user_param->size;

	num_of_qps_factor = (user_param->mr_per_qp) ? 1 : user_param->num_of_qps;

	/* holds the size of maximum between msg size and cycle buffer,
	 * aligned to cache line, it is multiplied by 2 to be used as
	 * send buffer(first half) and receive buffer(second half)
	 * with reference to number of flows and number of QPs
	 */
	ctx->buff_size = INC(BUFF_SIZE(ctx->size, ctx->cycle_buffer),
				 ctx->cache_line_size) * 2 * num_of_qps_factor * user_param->flows;
	ctx->send_qp_buff_size = ctx->buff_size / num_of_qps_factor / 2;
	ctx->flow_buff_size = ctx->send_qp_buff_size / user_param->flows;
	user_param->buff_size = ctx->buff_size;
	if (user_param->connection_type == UD)
		ctx->buff_size += ctx->cache_line_size;

	if (validation_is_async(user_param->data_validation)) {
		ctx->payload_size = ctx->size;

		struct validation_buffer_layout layout;
		if (compute_validation_layout(
			ctx->payload_size,
			user_param->validation_chunk_size,
			user_param->num_of_qps,
			user_param->validation_chunks_per_qp,
			(user_param->verb == READ),
			&layout) != 0) {
			fprintf(stderr, "Data validation: buffer layout "
				"computation failed (overflow?)\n");
			return FAILURE;
		}

		ctx->tail_markers_offset = layout.markers_offset;
		ctx->recv_slots_offset = layout.recv_slots_offset;
		ctx->atomic_returns_offset = layout.atomic_returns_offset;
		ctx->buff_size = layout.total_size;
	}
	ctx->memory = user_param->memory_create(user_param);

	return SUCCESS;
}
/******************************************************************************
 *
 ******************************************************************************/
void dealloc_ctx(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	qp_hist_destroy(&ctx->qp_hist);

	if (user_param->port_by_qp != NULL)
		free(user_param->port_by_qp);

	if (user_param->tposted != NULL)
		free(user_param->tposted);

	if (((user_param->tst == LAT || user_param->tst == FS_RATE) && user_param->test_type == DURATION) ||
		((user_param->tst == BW || user_param->tst == LAT_BY_BW) && (user_param->machine == CLIENT || user_param->duplex)) ||
		((user_param->tst == BW || user_param->tst == LAT_BY_BW) && has_recv_comp(user_param->verb) && user_param->machine == SERVER) ||
		(user_param->tst == FS_RATE && user_param->test_type == ITERATIONS))
		if (user_param->tcompleted != NULL)
			free(user_param->tcompleted);

	if (ctx->qp != NULL)
		free(ctx->qp);

	#ifdef HAVE_IBV_WR_API
	if (ctx->qpx != NULL)
		free(ctx->qpx);
	#ifdef HAVE_MLX5DV
	if (ctx->dv_qp != NULL)
		free(ctx->dv_qp);
	if (ctx->mkey != NULL)
		free(ctx->mkey);
	#endif
	if (ctx->r_dctn != NULL)
		free(ctx->r_dctn);
	#ifdef HAVE_DCS
	if (ctx->dci_stream_id != NULL)
		free(ctx->dci_stream_id);
	#endif
	#ifdef HAVE_AES_XTS
	if (ctx->dek != NULL)
		free(ctx->dek);
	#endif
	#ifdef HAVE_SIG_OFFLOAD
	if (ctx->domain != NULL)
		free(ctx->domain);
	if (ctx->t10dif_sig != NULL)
		free(ctx->t10dif_sig);
	#endif
	#endif
	if (ctx->mr != NULL)
		free(ctx->mr);
	if (ctx->buf != NULL)
		free(ctx->buf);
	if (ctx->mr_addr_offset != NULL)
		free(ctx->mr_addr_offset);
	#ifdef HAVE_CC_UNPROTECTED_ALLOC
	if (user_param->use_cc_unprotected && ctx->ibv_buf != NULL)
		free(ctx->ibv_buf);
	#endif
	if (user_param->machine == SERVER && ctx->validation_buf != NULL) {
		if (ctx->validation_buf[0])
			free(ctx->validation_buf[0]);
		free(ctx->validation_buf);
	}
	if ((user_param->tst == BW || user_param->tst == LAT_BY_BW) && (user_param->machine == CLIENT || user_param->duplex)) {
		if (ctx->my_addr != NULL)
			free(ctx->my_addr);
		if (ctx->rem_addr != NULL)
			free(ctx->rem_addr);
		if (ctx->scnt != NULL)
			free(ctx->scnt);
		if (ctx->ccnt != NULL)
			free(ctx->ccnt);

	} else if ((user_param->tst == BW || user_param->tst == LAT_BY_BW)
		   && has_recv_comp(user_param->verb) && user_param->machine == SERVER) {
		if (ctx->my_addr != NULL)
			free(ctx->my_addr);
	}

	if (user_param->machine == CLIENT || user_param->tst == LAT || user_param->duplex) {
		if (ctx->sge_list != NULL)
			free(ctx->sge_list);
		if (ctx->current_send_buffer_offset != NULL)
			free(ctx->current_send_buffer_offset);
		if (ctx->current_remote_recv_offset != NULL)
			free(ctx->current_remote_recv_offset);
		if (ctx->atomic_sge_list != NULL)
			free(ctx->atomic_sge_list);
		if (ctx->wr != NULL)
			free(ctx->wr);
		if (ctx->rem_qpn != NULL)
			free(ctx->rem_qpn);

		if ((user_param->verb == SEND && user_param->connection_type == UD) ||
				user_param->connection_type == DC || user_param->connection_type == SRD) {
		if (ctx->ah != NULL)
			free(ctx->ah);
		}
	} else if ((user_param->verb == READ || user_param->verb == WRITE || user_param->verb == WRITE_IMM) && user_param->connection_type == SRD) {
		if (ctx->ah != NULL)
			free(ctx->ah);
	}

	if (has_recv_comp(user_param->verb) && (user_param->tst == LAT || user_param->machine == SERVER || user_param->duplex)) {
		if (ctx->recv_sge_list != NULL)
			free(ctx->recv_sge_list);
		if (ctx->rwr != NULL)
			free(ctx->rwr);
		if (ctx->rx_buffer_addr != NULL)
			free(ctx->rx_buffer_addr);
	}

	if (ctx->memory != NULL) {
		ctx->memory->destroy(ctx->memory);
		ctx->memory = NULL;
	}
}

void rdma_cm_destroy_master(struct pingpong_context *ctx)
{
	if (ctx->cma_master.channel) {
		rdma_destroy_event_channel(ctx->cma_master.channel);
		ctx->cma_master.channel = NULL;
	}
	if (ctx->cma_master.rai) {
		rdma_freeaddrinfo(ctx->cma_master.rai);
		ctx->cma_master.rai = NULL;
	}
	if (ctx->cma_master.nodes) {
		free(ctx->cma_master.nodes);
		ctx->cma_master.nodes = NULL;
	}
}

/******************************************************************************
 *
 ******************************************************************************/
int destroy_ctx(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int i, dereg_counter, rc;
	int test_result = 0;
	int num_of_qps = user_param->num_of_qps;
	int dct_only = (user_param->machine == SERVER && !(user_param->duplex || user_param->tst == LAT));

	qp_hist_destroy(&ctx->qp_hist);

	if (user_param->wait_destroy) {
		printf(" Waiting %u seconds before releasing resources...\n",
		       user_param->wait_destroy);
		sleep(user_param->wait_destroy);
	}

	dereg_counter = (user_param->mr_per_qp) ? user_param->num_of_qps : 1;

	if (user_param->work_rdma_cm == ON) {
		rc = rdma_cm_disconnect_nodes(ctx, user_param);
		if (rc) {
			fprintf(stderr, "Failed to disconnect RDMA CM nodes.\n");
		}
		rdma_cm_destroy_qps(ctx, user_param);
	}

	if (user_param->work_rdma_cm == ON && ctx->cm_id)
		rdma_disconnect(ctx->cm_id);

	/* in dc with bidirectional,
	 * there are send qps and recv qps. the actual number of send/recv qps
	 * is num_of_qps / 2.
	 */
	if (user_param->duplex || user_param->tst == LAT) {
		num_of_qps /= 2;
	}

	for (i = 0; i < user_param->num_of_qps; i++) {

		if ((((user_param->connection_type == DC && !((!(user_param->duplex || user_param->tst == LAT) && user_param->machine == SERVER)
							|| ((user_param->duplex || user_param->tst == LAT) && i >= num_of_qps))) ||
					user_param->connection_type == UD || user_param->connection_type == SRD) &&
				(user_param->tst == LAT || user_param->machine == CLIENT || user_param->duplex)) ||
				(user_param->connection_type == SRD && (user_param->verb == READ || user_param->verb == WRITE || user_param->verb == WRITE_IMM))) {

			if (user_param->ah_allocated == 1 && ctx->ah && ctx->ah[i]) {
				if (ibv_destroy_ah(ctx->ah[i])) {
					fprintf(stderr, "Failed to destroy AH\n");
					test_result = 1;
				}
				ctx->ah[i] = NULL;
			}
		}
		if (user_param->work_rdma_cm == OFF) {
			if (ctx->qp && ctx->qp[i]) {
				if (ibv_destroy_qp(ctx->qp[i])) {
					fprintf(stderr, "Couldn't destroy QP - %s\n", strerror(errno));
					test_result = 1;
				}
				ctx->qp[i] = NULL;
			}
		}
	}

	if (user_param->srq_exists) {
		if (ibv_destroy_srq(ctx->srq)) {
			fprintf(stderr, "Couldn't destroy SRQ\n");
			test_result = 1;
		}
	}

	#ifdef HAVE_XRCD
	if (user_param->use_xrc) {

		if (ibv_close_xrcd(ctx->xrc_domain)) {
			fprintf(stderr, "Couldn't destroy XRC domain\n");
			test_result = 1;
		}

		if (ctx->fd >= 0 && close(ctx->fd)) {
			fprintf(stderr, "Couldn't close the file for the XRC Domain\n");
			test_result = 1;
		}

	}
	#endif

	if (ibv_destroy_cq(ctx->send_cq)) {
		fprintf(stderr, "Failed to destroy CQ - %s\n", strerror(errno));
		test_result = 1;
	}

	if (has_recv_comp(user_param->verb) || (user_param->connection_type == DC && !dct_only)){
		if (ibv_destroy_cq(ctx->recv_cq)) {
				fprintf(stderr, "Failed to destroy CQ - %s\n", strerror(errno));
				test_result = 1;
			}
	}

	for (i = 0; i < dereg_counter; i++) {
		if (ibv_dereg_mr(ctx->mr[i])) {
			fprintf(stderr, "Failed to deregister MR #%d\n", i+1);
			test_result = 1;
		}
	}

	for (i = 0; i < dereg_counter; i++) {
		#ifdef HAVE_CC_UNPROTECTED_ALLOC
		if (user_param->use_cc_unprotected)
			ibv_free_buf(ctx->ibv_buf[i]);
		else
		#endif
			ctx->memory->free_buffer(ctx->memory, 0, ctx->buf[i], ctx->buff_size);
	}

	if (ctx->send_rcredit) {
		if (ibv_dereg_mr(ctx->credit_mr)) {
			fprintf(stderr, "Failed to deregister send credit MR\n");
			test_result = 1;
		}
		free(ctx->ctrl_buf);
		free(ctx->ctrl_sge_list);
		free(ctx->ctrl_wr);
	}

	#ifdef HAVE_REG_MR_EX
	if(ctx->dmah) {
		if (ibv_dealloc_dmah(ctx->dmah)) {
			fprintf(stderr, "Failed to deallocate DMAH - %s\n", strerror(errno));
			test_result = 1;
		}
	}
	#endif

	#ifdef HAVE_AES_XTS
	if(user_param->aes_xts){
		for(i = 0; i < user_param->data_enc_keys_number; i++) {
			if (mlx5dv_dek_destroy(ctx->dek[i]))
				fprintf(stderr, "Failed to destroy data encryption key.\n");
		}

		for(i = 0; i < user_param->num_of_qps; i++) {
			if (mlx5dv_destroy_mkey(ctx->mkey[i]))
				fprintf(stderr, "Failed to destroy MKey.\n");
		}
	}
	#endif

	#ifdef HAVE_SIG_OFFLOAD
	if(user_param->sig_offload){
		for(i = 0; i < user_param->num_of_qps; i++) {
			if (mlx5dv_destroy_mkey(ctx->mkey[i]))
				fprintf(stderr, "Failed to destroy MKey.\n");
		}
	}
	#endif

	if (ctx->pad && ctx->pad != ctx->pd) {
		if (ibv_dealloc_pd(ctx->pad)) {
			fprintf(stderr, "Failed to deallocate PAD - %s\n", strerror(errno));
			test_result = 1;
		}
	}

	#ifdef HAVE_TD_API
	if (user_param->no_lock && ctx->td) {
		if (ibv_dealloc_td(ctx->td)) {
			fprintf(stderr, "Failed to deallocate TD - %s\n", strerror(errno));
			test_result = 1;
		}
	}
	#endif

	if (ibv_dealloc_pd(ctx->pd)) {
		fprintf(stderr, "Failed to deallocate PD - %s\n", strerror(errno));
		test_result = 1;
	}
	ctx->pd = NULL;

	if (ctx->send_channel) {
		if (ibv_destroy_comp_channel(ctx->send_channel)) {
			fprintf(stderr, "Failed to close send event channel\n");
			test_result = 1;
		}
		ctx->send_channel = NULL;
	}

	if (ctx->recv_channel) {
		if (ibv_destroy_comp_channel(ctx->recv_channel)) {
			fprintf(stderr, "Failed to close receive event channel\n");
			test_result = 1;
		}
		ctx->recv_channel = NULL;
	}

	if (user_param->use_rdma_cm == OFF) {
		if (ibv_close_device(ctx->context)) {
			fprintf(stderr, "Failed to close device context\n");
			test_result = 1;
		}
	}

	#ifdef HAVE_CC_UNPROTECTED_ALLOC
	if (user_param->use_cc_unprotected)
		free(ctx->ibv_buf);
	#endif
	free(ctx->qp);
	ctx->qp = NULL;

	#ifdef HAVE_IBV_WR_API
	free(ctx->qpx);
	ctx->qpx = NULL;
	free(ctx->r_dctn);
	ctx->r_dctn = NULL;
	#ifdef HAVE_DCS
	free(ctx->dci_stream_id);
	ctx->dci_stream_id = NULL;
	#endif
	#endif
	#ifdef HAVE_AES_XTS
	if(user_param->aes_xts) {
		free(ctx->dek);
		ctx->dek = NULL;
		free(ctx->mkey);
		ctx->mkey = NULL;
	}
	#endif
	free(user_param->tposted);
	user_param->tposted = NULL;
	if ((user_param->tst == BW || user_param->tst == LAT_BY_BW ) && (user_param->machine == CLIENT || user_param->duplex)) {
		free(user_param->tcompleted);
		free(ctx->my_addr);
		free(ctx->rem_addr);
		free(ctx->scnt);
		free(ctx->ccnt);
	}
	else if ((user_param->tst == BW || user_param->tst == LAT_BY_BW )
		 && has_recv_comp(user_param->verb)
		 && user_param->machine == SERVER) {
		free(user_param->tcompleted);
		free(ctx->my_addr);
	}
	if (user_param->machine == CLIENT || user_param->tst == LAT || user_param->duplex) {

		free(ctx->sge_list);
		free(ctx->current_send_buffer_offset);
		free(ctx->current_remote_recv_offset);
		free(ctx->atomic_sge_list);
		free(ctx->wr);
	}

	if (has_recv_comp(user_param->verb)
	    && (user_param->tst == LAT || user_param->machine == SERVER || user_param->duplex)) {

		free(ctx->rx_buffer_addr);
		free(ctx->recv_sge_list);
		free(ctx->rwr);
	}

	if (user_param->work_rdma_cm == ON) {
		for (i = 0; i < user_param->num_of_qps; i++) {
			ctx->cma_master.nodes[i].connected = 0;
		}
		rdma_cm_destroy_cma(ctx, user_param);
		rdma_cm_destroy_master(ctx);
	}

	if (user_param->counter_ctx) {
		counters_close(user_param->counter_ctx);
	}

	if (ctx->memory != NULL) {
		ctx->memory->destroy(ctx->memory);
		ctx->memory = NULL;
	}

	return test_result;
}

/******************************************************************************
 *
 ******************************************************************************/
#ifdef HAVE_EX_ODP
static int check_odp_transport_caps(struct perftest_parameters *user_param, uint32_t caps)
{
	static char conn_str[][7] = {"RC", "UC", "UD", "RawEth", "XRC", "DC", "SRD"};
	int conn = user_param->connection_type;
	VerbType verb = user_param->verb;
	MachineType machine = user_param->machine;
	int duplex = user_param->duplex;

	if ((verb == SEND || verb == SEND_IMM) && duplex == OFF && machine == CLIENT) {
		if (!(caps & IBV_ODP_SUPPORT_SEND)) {
			fprintf(stderr, " ODP Send is not supported for %s transport.\n", conn_str[conn]);
			return 0;
		}
	} else if ((verb == SEND || verb == SEND_IMM) && duplex == OFF && machine == SERVER) {
		if (!(caps & (IBV_ODP_SUPPORT_RECV | IBV_ODP_SUPPORT_SRQ_RECV))) {
			fprintf(stderr, " ODP Recv is not supported for %s transport.\n", conn_str[conn]);
			return 0;
		}
	} else if ((verb == SEND || verb == SEND_IMM) && duplex == ON) {
		if (!(caps & IBV_ODP_SUPPORT_SEND &&
		      caps & (IBV_ODP_SUPPORT_RECV | IBV_ODP_SUPPORT_SRQ_RECV))) {
			fprintf(stderr, " ODP bidirectional Send is not supported for %s transport.\n", conn_str[conn]);
			return 0;
		}
	} else if ((verb == WRITE || verb == WRITE_IMM) && !(caps & IBV_ODP_SUPPORT_WRITE)) {
		fprintf(stderr, " ODP Write is not supported for %s transport.\n", conn_str[conn]);
		return 0;
	} else if (verb == READ && !(caps & IBV_ODP_SUPPORT_READ)) {
		fprintf(stderr, " ODP Read is not supported for %s transport.\n", conn_str[conn]);
		return 0;
	} else if (verb == ATOMIC && !(caps & IBV_ODP_SUPPORT_ATOMIC)) {
		fprintf(stderr, " ODP Atomics are not supported for %s transport.\n", conn_str[conn]);
		return 0;
	}

	return 1;
}

static int check_odp_support(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	struct ibv_device_attr_ex dattr;
	int conn = user_param->connection_type;
	int ret = ibv_query_device_ex(ctx->context, NULL, &dattr);

	if (ret) {
		fprintf(stderr, " Couldn't query device for On-Demand Paging capabilities.\n");
		return 0;
	}

	/* These capabilities must be set by device drivers. */
	if (!(dattr.odp_caps.general_caps & IBV_ODP_SUPPORT)) {
		fprintf(stderr, " The device does not support On-Demand Paging.\n");
		return 0;
	}

	switch (conn) {
	case RC:
		if ( !check_odp_transport_caps(user_param,
					       dattr.odp_caps.per_transport_caps.rc_odp_caps) )
			return 0;
		break;

	case UC:
		fprintf(stderr," ODP is not available on UC transport.\n");
		return 0;

	case UD:
		/* Checking UD caps is problematic for some devices because UD recive supports ODP from NIC
		* perspective but capabilaties are registered as off, so let's skip checking them. */
		break;

	case XRC:
		if ( !check_odp_transport_caps(user_param, dattr.xrc_odp_caps) )
			return 0;
		break;

	case DC:
		/* A Dynamically Connected transport service is specific to mlx5 devices.
		 * ODP is available, but the device driver does not register the capabilities,
		 * so we cannot get them with ibv_query_device_ex(). They are configured in
		 * libmlx5 and can be gained with an experimental API ibv_exp_query_device(),
		 * but we should stick to generic functions, so let's skip checking them. */
		break;

	case SRD:
		/* Scalable Reliable Datagram is Ethernet-based transport protocol specific to
		 * AWS Elastic Fabric Adapter. ODP is not implemented. */
		fprintf(stderr, " ODP is not available on SRD transport.\n");
		return 0;

	default:
		fprintf(stderr, " Unsupported connection type.\n");
		return 0;
	}

	return 1;
}
#endif

/******************************************************************************
 *
 ******************************************************************************/
static uint32_t get_device_vendor(struct ibv_context *context)
{
	struct ibv_device_attr device_attr;
	memset(&device_attr, 0, sizeof(device_attr));

	if (ibv_query_device(context, &device_attr)) {
		fprintf(stderr, "Failed to query device vendor id\n");
		return 1;
	}

	return device_attr.vendor_id;
}

/******************************************************************************
 *
 ******************************************************************************/
#ifdef HAVE_SIG_OFFLOAD
static int is_sig_offload_supported(struct ibv_context *ibv_ctx)
{
	uint32_t is_mlnx_device = get_device_vendor(ibv_ctx) == MLNX_VENDOR_ID;

	if (!is_mlnx_device)
		return 0;

	struct mlx5dv_context ctx = {
		.comp_mask = MLX5DV_CONTEXT_MASK_SIGNATURE_OFFLOAD,
	};

	if (mlx5dv_query_device(ibv_ctx, &ctx)) {
		fprintf(stderr, "Failed to query device capabilities\n");
		return 0;
	}

	if (!(ctx.sig_caps.t10dif_bg & MLX5DV_SIG_T10DIF_BG_CAP_CRC))
		return 0;

	return 1;
}
#endif
/******************************************************************************
 *
 ******************************************************************************/

int create_reg_cqs(struct pingpong_context *ctx,
		   struct perftest_parameters *user_param,
		   int tx_buffer_depth, int need_recv_cq)
{
	int recv_cq_depth = ctx->active_recv_qps ?
			    ctx->rposted * ctx->active_recv_qps :
			    user_param->rx_depth * user_param->num_of_qps;

#ifdef HAVE_CQ_EX
	struct ibv_cq_init_attr_ex send_cq_attr = {
		.cqe = tx_buffer_depth * user_param->num_of_qps,
		.cq_context = NULL,
		.channel = ctx->send_channel,
		.comp_vector = user_param->eq_num,
	};

	if (ctx->pad != ctx->pd) {
		send_cq_attr.parent_domain = ctx->pad;
		send_cq_attr.comp_mask = IBV_CQ_INIT_ATTR_MASK_PD;
	}
	ctx->send_cq = ibv_cq_ex_to_cq(ibv_create_cq_ex(ctx->context, &send_cq_attr));
	if (!ctx->send_cq) {
		if (ctx->pad == ctx->pd && errno == EOPNOTSUPP)
			goto cq_ex_not_supported;
		fprintf(stderr, "Couldn't create CQ\n");
		return FAILURE;
	}

	if (need_recv_cq) {
		struct ibv_cq_init_attr_ex recv_cq_attr = {
			.cqe = recv_cq_depth,
			.cq_context = NULL,
			.channel = ctx->recv_channel,
			.comp_vector = user_param->eq_num,
		};
		if (ctx->pad != ctx->pd) {
			recv_cq_attr.parent_domain = ctx->pad;
			recv_cq_attr.comp_mask = IBV_CQ_INIT_ATTR_MASK_PD;
		}
		ctx->recv_cq = ibv_cq_ex_to_cq(ibv_create_cq_ex(ctx->context, &recv_cq_attr));
		if (!ctx->recv_cq) {
			fprintf(stderr, "Couldn't create a receiver CQ\n");
			return FAILURE;
		}
	}
	return SUCCESS;

cq_ex_not_supported:
#endif
	ctx->send_cq = ibv_create_cq(ctx->context,tx_buffer_depth *
					user_param->num_of_qps, NULL, ctx->send_channel, user_param->eq_num);
	if (!ctx->send_cq) {
		fprintf(stderr, "Couldn't create CQ\n");
		return FAILURE;
	}

	if (need_recv_cq) {
		ctx->recv_cq = ibv_create_cq(ctx->context, recv_cq_depth, NULL,
					    ctx->recv_channel, user_param->eq_num);
		if (!ctx->recv_cq) {
			fprintf(stderr, "Couldn't create a receiver CQ\n");
			return FAILURE;
		}
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
int create_cqs(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	int ret;
	int dct_only = 0, need_recv_cq = 0;
	int tx_buffer_depth = (validation_is_async(user_param->data_validation)) ? user_param->tx_depth * 3 : user_param->tx_depth;

	if (user_param->connection_type == DC) {
		dct_only = (user_param->machine == SERVER && !(user_param->duplex || user_param->tst == LAT));
	}

	if (dct_only)
		tx_buffer_depth = user_param->rx_depth;

	if ((user_param->connection_type == DC && !dct_only) || has_recv_comp(user_param->verb))
		need_recv_cq = 1;

	ret = create_reg_cqs(ctx, user_param, tx_buffer_depth, need_recv_cq);

	return ret;
}

/******************************************************************************
 *
 ******************************************************************************/
static int setup_mr_flags(struct perftest_parameters *user_param)
{
	int flags = IBV_ACCESS_LOCAL_WRITE;

	#ifdef HAVE_EX_ODP
	if (user_param->use_odp) {
		flags |= IBV_ACCESS_ON_DEMAND;
	}
	#endif

	if (user_param->verb == WRITE || user_param->verb == WRITE_IMM) {
		flags |= IBV_ACCESS_REMOTE_WRITE;
		if (validation_is_async(user_param->data_validation)) {
			flags |= IBV_ACCESS_REMOTE_ATOMIC | IBV_ACCESS_REMOTE_READ;
		}
	} else if (user_param->verb == READ) {
		flags |= IBV_ACCESS_REMOTE_READ;
		if (validation_is_async(user_param->data_validation)) {
			flags |= IBV_ACCESS_REMOTE_ATOMIC;  /* For FETCH_AND_ADD on tail_markers */
		}
		if (user_param->transport_type == IBV_TRANSPORT_IWARP)
			flags |= IBV_ACCESS_REMOTE_WRITE;
	} else if (user_param->verb == ATOMIC) {
		flags |= IBV_ACCESS_REMOTE_ATOMIC;
	}

#ifdef HAVE_RO
	if (user_param->disable_pcir == 0) {
		flags |= IBV_ACCESS_RELAXED_ORDERING;
	}
#endif

	return flags;
}

static void generate_buffer_data(struct pingpong_context *ctx,
				 struct perftest_parameters *user_param,
				 void* buf)
{
	uint64_t i;
	uint32_t *buf_ptr = (uint32_t*)buf;
	uint32_t current_data;

	if (validation_is_sync(user_param->data_validation)) {
		if (user_param->machine == SERVER) {
			current_data = ctx->data_validation_hint;
		} else {
			if (user_param->validation_fill == VALIDATION_FILL_SERIAL) {
				current_data = user_param->data_start_value;
			} else {
				current_data = init_perftest_rand_state();
			}
			ctx->data_validation_hint = current_data;
		}
	} else {
		current_data = init_perftest_rand_state();
	}

	if (user_param->has_payload_modification) {
		for (i = 0; i < ctx->buff_size; i++) {
			((char*)buf)[i] = user_param->payload_content[i % user_param->payload_length];
		}
	} else {
		for (i = 0; i < ctx->buff_size/4; i++) {
			if (user_param->validation_fill == VALIDATION_FILL_SERIAL) {
				buf_ptr[i] = htonl(current_data);
				current_data++;
			} else {
				buf_ptr[i] = htonl(perftest_rand(&current_data));
			}
		}
	}
}

static int initialize_buffer_content(struct pingpong_context *ctx,
				     struct perftest_parameters *user_param,
				     int qp_index, bool can_init_mem)
{
	/* Data validation: fill patterns on host, then copy to device */
	if (validation_is_async(user_param->data_validation)) {
		uint64_t payload_size = ctx->size;
		uint64_t i;

		char *host_buf = (char *)malloc(ctx->buff_size);
		if (!host_buf) {
			fprintf(stderr, "Failed to allocate host buffer for data validation init\n");
			return -1;
		}

		memset(host_buf, 0, ctx->buff_size);

		for (i = 0; i < VALIDATION_PATTERNS_COUNT; i++) {
			uint8_t value = validation_cycle_to_pattern(i);
			memset(host_buf + i * payload_size, value, payload_size);
		}

		/* READ: seed tail_markers to 1 so first FETCH_AND_ADD returns non-zero */
		if (user_param->verb == READ) {
			uint64_t *markers = (uint64_t*)(host_buf + ctx->tail_markers_offset);
			for (i = 0; i < user_param->num_of_qps * user_param->validation_chunks_per_qp; i++)
				markers[i] = 1;
		}

		if (user_param->data_validation_debug) {
			printf("Data validation: Initialized patterns (0x01, 0x02, 0x03), payload_size=%lu\n",
			       (unsigned long)payload_size);
			printf("Data validation: tail_markers at offset %lu, "
			       "recv_slots at offset %lu, total buffer %lu "
			       "(64-byte aligned)\n",
			       (unsigned long)ctx->tail_markers_offset,
			       (unsigned long)ctx->recv_slots_offset,
			       (unsigned long)ctx->buff_size);
		}

		if (ctx->memory && ctx->memory->copy_host_to_buffer) {
			ctx->memory->copy_host_to_buffer(ctx->buf[qp_index], host_buf, ctx->buff_size);
			if (user_param->data_validation_debug)
				printf("Data validation: Copied %lu bytes to device memory\n", ctx->buff_size);
		} else {
			memcpy(ctx->buf[qp_index], host_buf, ctx->buff_size);
		}

		free(host_buf);
		return 0;
	}

	if (!can_init_mem)
		return 0;

	if (((user_param->verb == WRITE || user_param->verb == WRITE_IMM) && user_param->tst == LAT) ||
	    (validation_is_sync(user_param->data_validation) && user_param->machine == SERVER)) {
		memset(ctx->buf[qp_index], 0, ctx->buff_size);
	} else {
		generate_buffer_data(ctx, user_param, ctx->buf[qp_index]);
	}

	return 0;
}

static uint64_t get_mr_iova(struct pingpong_context *ctx,
			    struct perftest_parameters *user_param, int qp_index)
{
	return user_param->use_mr_iova ? user_param->mr_iova : (uint64_t)ctx->buf[qp_index];
}

#ifdef HAVE_REG_MR_EX
static struct ibv_mr *register_mr_ex(struct pingpong_context *ctx,
				     struct perftest_parameters *user_param,
				     int qp_index, int flags, int dmabuf_fd,
				     uint64_t dmabuf_offset)
{
	struct ibv_mr_init_attr in = {};
	in.access = flags;
	in.length = ctx->buff_size;

	if (dmabuf_fd) {
		/* DMABUF case: use FD, IOVA and FD_OFFSET instead of ADDR */
		in.comp_mask = IBV_REG_MR_MASK_FD | IBV_REG_MR_MASK_IOVA | IBV_REG_MR_MASK_FD_OFFSET;
		in.fd = dmabuf_fd;
		in.iova = get_mr_iova(ctx, user_param, qp_index);
		in.fd_offset = dmabuf_offset;
		if (user_param->output == FULL_VERBOSITY)
			printf("Calling ibv_reg_mr_ex with dmabuf(offset=%lu, size=%lu, addr=%p, fd=%d) for QP #%d\n",
				dmabuf_offset, ctx->buff_size, ctx->buf[qp_index], dmabuf_fd, qp_index);
#ifdef HAVE_CC_UNPROTECTED_ALLOC
	} else if (user_param->use_cc_unprotected) {
		in.comp_mask = IBV_REG_MR_MASK_BUF | IBV_REG_MR_MASK_ADDR;
		in.addr = ctx->buf[qp_index];
		in.buf = ctx->ibv_buf[qp_index];
#endif
	} else {
		in.comp_mask = IBV_REG_MR_MASK_ADDR;
		in.addr = ctx->buf[qp_index];
		if (user_param->use_mr_iova) {
			in.comp_mask |= IBV_REG_MR_MASK_IOVA;
			in.iova = user_param->mr_iova;
		}
	}

	if (user_param->processing_hints != -1) {
		/* Add DMAH mask for TPH support */
		in.comp_mask |= IBV_REG_MR_MASK_DMAH;
		in.dmah = ctx->dmah;
	}

	return ibv_reg_mr_ex(ctx->pad, &in);
}
#endif

static struct ibv_mr *register_mr(struct pingpong_context *ctx,
				   struct perftest_parameters *user_param,
				   int qp_index, int flags, int dmabuf_fd,
				   uint64_t dmabuf_offset)
{
	if (dmabuf_fd) {
#ifdef HAVE_REG_DMABUF_MR
		/* DMABUF registration using standard API */
#ifdef HAVE_DATA_DIRECT
		if (user_param->use_data_direct) {
			char data_direct_path[PATH_MAX];
			int error = 0;
			error = mlx5dv_get_data_direct_sysfs_path(ctx->context, data_direct_path, PATH_MAX);
			if (error) {
				fprintf(stderr, "Couldn't get data direct sysfs path with error=%d\n", error);
				if (error == ENODEV)
					fprintf(stderr, "No data direct support\n");
				return NULL;
			}
			if (user_param->output == FULL_VERBOSITY) {
				printf("Using data direct device at /sys%s\n", data_direct_path);
				printf("Calling mlx5dv_reg_dmabuf_mr(offset=%lu, size=%lu, addr=%p, fd=%d) for QP #%d\n",
						dmabuf_offset, ctx->buff_size, ctx->buf[qp_index], dmabuf_fd, qp_index);
			}
			return mlx5dv_reg_dmabuf_mr(
				ctx->pd, dmabuf_offset,
				ctx->buff_size, get_mr_iova(ctx, user_param, qp_index),
				dmabuf_fd,
				flags, MLX5DV_REG_DMABUF_ACCESS_DATA_DIRECT
				);
		} else
#endif
		{
			if (user_param->output == FULL_VERBOSITY)
				printf("Calling ibv_reg_dmabuf_mr(offset=%lu, size=%lu, addr=%p, fd=%d) for QP #%d\n",
					dmabuf_offset, ctx->buff_size, ctx->buf[qp_index], dmabuf_fd, qp_index);
			return ibv_reg_dmabuf_mr(
				ctx->pd, dmabuf_offset,
				ctx->buff_size, get_mr_iova(ctx, user_param, qp_index),
				dmabuf_fd,
				flags
				);
		}
#else
		fprintf(stderr, "DMABUF requested but not supported in this build\n");
		return NULL;
#endif
	} else {
		/* Regular memory registration using standard API */
		if (user_param->use_mr_iova) {
#ifdef HAVE_REG_MR_IOVA
			return ibv_reg_mr_iova(ctx->pad, ctx->buf[qp_index], ctx->buff_size,
					       user_param->mr_iova, flags);
#else
			errno = EOPNOTSUPP;
			return NULL;
#endif
		}
		return ibv_reg_mr(ctx->pad, ctx->buf[qp_index], ctx->buff_size, flags);
	}
}

static int register_memory_region(struct pingpong_context *ctx,
				  struct perftest_parameters *user_param,
				  int qp_index, int flags, int dmabuf_fd,
				  uint64_t dmabuf_offset)
{
	struct ibv_mr *mr = NULL;

	/* Select the appropriate registration function */
	struct ibv_mr *(*register_func)(struct pingpong_context *ctx,
					struct perftest_parameters *user_param,
					int qp_index, int flags, int dmabuf_fd,
					uint64_t dmabuf_offset);

#ifdef HAVE_REG_MR_EX
	/* Use extended API unless data_direct is requested (requires mlx5dv_reg_dmabuf_mr) */
	if (!(user_param->use_data_direct && dmabuf_fd)) {
		register_func = register_mr_ex;
	} else {
		register_func = register_mr;
	}
#else
	/* Use legacy registration when extended API is not available */
	register_func = register_mr;
#endif

	mr = register_func(ctx, user_param, qp_index, flags, dmabuf_fd, dmabuf_offset);

	if (!mr && (errno == EOPNOTSUPP || errno == EPROTONOSUPPORT || errno == EIO) &&
	    register_func != register_mr) {
		/* If extended registration is not supported, fall back to standard registration */
		register_func = register_mr;
		mr = register_func(ctx, user_param, qp_index, flags, dmabuf_fd, dmabuf_offset);
	}

	if (!mr) {
		fprintf(stderr, "Couldn't allocate MR with error=%d\n", errno);

		if (dmabuf_fd && errno == EOPNOTSUPP) {
			/* EOPNOTSUPP here is the kernel RDMA driver declining the
			 * dma_buf, not a userspace limitation: the device has no
			 * .reg_user_mr_dmabuf, or it has one that rejected this
			 * importer/exporter pair. */
			fprintf(stderr,
				"This RDMA device's kernel driver does not support "
				"dma_buf memory regions\n");
			close(dmabuf_fd);
		}

		return FAILURE;
	}

	ctx->mr[qp_index] = mr;

	if (dmabuf_fd) {
		close(dmabuf_fd);
	}

	return SUCCESS;
}

int create_single_mr(struct pingpong_context *ctx, struct perftest_parameters *user_param, int qp_index)
{
	bool can_init_mem = true;
	int dmabuf_fd = 0;
	uint64_t dmabuf_offset = 0;

	if (user_param->use_odp) {
		if ( !check_odp_support(ctx, user_param) )
			return FAILURE;
	}

	#ifdef HAVE_CC_UNPROTECTED_ALLOC
	if (user_param->use_cc_unprotected) {
		ctx->buf[qp_index] = ibv_alloc_buf(ctx->pad, ctx->buff_size,
						   &ctx->ibv_buf[qp_index]);
		if (!ctx->buf[qp_index]) {
			fprintf(stderr, "ibv_alloc_buf failed\n");
			return FAILURE;
		}
		memset(ctx->buf[qp_index], 0, ctx->buff_size);
	} else
	#endif
	{
		if (user_param->memory_type == MEMORY_MMAP) {
			#if defined(__FreeBSD__)
			posix_memalign(ctx->buf, user_param->cycle_buffer, ctx->buff_size);
			#else
			ctx->buf = memalign(user_param->cycle_buffer, ctx->buff_size);
			#endif
		}

		if (ctx->memory->allocate_buffer(ctx->memory, user_param->cycle_buffer, ctx->buff_size,
							&dmabuf_fd, &dmabuf_offset, &ctx->buf[qp_index],
							&can_init_mem)) {
			return FAILURE;
		}
	}

	/* Setup access flags */
	int flags = setup_mr_flags(user_param);

	if (user_param->use_mr_iova) {
		/* The kernel requires the IOVA and the start address to share the page offset */
		uint64_t page_mask = sysconf(_SC_PAGESIZE) - 1;
		uint64_t start = dmabuf_fd ? dmabuf_offset : (uintptr_t)ctx->buf[qp_index];

		if ((user_param->mr_iova ^ start) & page_mask) {
			fprintf(stderr, "--mr_iova=%#" PRIx64 " must have the same page offset as the buffer start (%#" PRIx64 ")\n",
				user_param->mr_iova, start);
			return FAILURE;
		}
		if (user_param->output == FULL_VERBOSITY)
			printf("Registering MR #%d of %" PRIu64 " bytes at IOVA %#" PRIx64 " (buffer %p)\n",
			       qp_index, ctx->buff_size, user_param->mr_iova, ctx->buf[qp_index]);
	}

	/* Register memory region */
	if (register_memory_region(ctx, user_param, qp_index, flags, dmabuf_fd, dmabuf_offset) != SUCCESS) {
		#ifdef HAVE_CC_UNPROTECTED_ALLOC
		if (user_param->use_cc_unprotected)
			ibv_free_buf(ctx->ibv_buf[qp_index]);
		#endif
		return FAILURE;
	}

	if (ctx->mr_addr_offset)
		ctx->mr_addr_offset[qp_index] = user_param->mr_iova - (uintptr_t)ctx->buf[qp_index];

	if (user_param->use_null_mr) {
		ctx->null_mr = ibv_alloc_null_mr(ctx->pd);
		if (!ctx->null_mr) {
			fprintf(stderr, "Couldn't create null MR\n");
			return FAILURE;
		}
	}

	if (!user_param->data_validation || qp_index == 0) {
		if (initialize_buffer_content(ctx, user_param, qp_index, can_init_mem))
			return FAILURE;
	}

	return SUCCESS;
}


static int create_payload(struct perftest_parameters *user_param)
{
	char* file_content;
	char* token;
	int payload_file_size;
	int counter = 0;
	FILE* fptr;

	/* read payload text file */
	fptr = fopen(user_param->payload_file_path, "r");
	if (!fptr)
	{
		fprintf(stderr, "Failed to open '%s'\n", user_param->payload_file_path);
		return 1;
	}

	/* get payload file size*/
	fseek(fptr, 0, SEEK_END);
	payload_file_size = ftell(fptr);
	fseek(fptr, 0, SEEK_SET);

	if (payload_file_size <= 0) {
		fprintf(stderr, "Payload size should be greater than 0\n");
		fclose(fptr);
		return 1;
	}

	/* read payload file content*/
	ALLOCATE(file_content, char, payload_file_size + 1);
	if (payload_file_size != fread(file_content, 1, payload_file_size, fptr)) {
		fprintf(stderr, "Failed to read payload file\n");
		free(file_content);
		fclose(fptr);
		return 1;
	}

	file_content[payload_file_size] = '\0';
	/* allocate buffer for the payload*/
	ALLOCATE(user_param->payload_content, char, user_param->size + 1);

	/* get token in DWORD form: '0xaaaaaaaa' */
	token = strtok(file_content, ",");

	do {
			int i;
			char current_byte_chars[2];
			if (strlen(token) != 10) {
				fprintf(stderr, "Failed to parse DWORD number: %d\n", counter/4);
				free(user_param->payload_content);
				free(file_content);
				fclose(fptr);
				return 1;
			}
			for(i = 0; i < 8; i += 2){
				current_byte_chars[0] = token[8-i];
				current_byte_chars[1] = token[9-i];
				if (!isxdigit(current_byte_chars[0]) || !isxdigit(current_byte_chars[1])) {
					fprintf(stderr, "Invalid hex char in DWORD number: %d\n", counter/4);
					free(user_param->payload_content);
					free(file_content);
					fclose(fptr);
					return 1;
				}
				user_param->payload_content[counter] = (char) strtol(current_byte_chars, NULL, 16);

				counter++;
				if (counter == user_param->size)
					break;
			}
		token = strtok(NULL, ",\n");
	} while (token != NULL && counter < user_param->size);

	user_param->payload_content[counter] = '\0';
	user_param->payload_length = counter;
	free(file_content);
	fclose(fptr);

	return 0;
}

static void write_buffer_to_file(void *buf, FILE *dump_file, uint64_t buff_size) {
	for (uint64_t i = 0; i < buff_size; i++) {
		if (i % 16 == 0) fprintf(dump_file, "%06lx: ", i);
		fprintf(dump_file, "%02x ", ((unsigned char*)buf)[i]);
		if (i % 16 == 15) fprintf(dump_file, "\n");
	}
	if (buff_size % 16 != 0) fprintf(dump_file, "\n");
}

static void dump_validation_failure_debug_info(struct pingpong_context *ctx,
				       struct perftest_parameters *user_param,
				       uint64_t expected_data_addr,
				       uint64_t actual_data_addr,
				       uint32_t data_length,
				       uint32_t recv_offset,
				       int qp_index)
{
	char filename[256];
	FILE *dump_file;
	time_t now;
	struct tm *tm_info;
	char timestamp[64];
	void *copy_buff;
	int i;
	void *full_actual_buf;

	time(&now);
	tm_info = localtime(&now);
	strftime(timestamp, sizeof(timestamp), "%Y%m%d_%H%M%S", tm_info);

	snprintf(filename, sizeof(filename), "/tmp/perftest_validation_failure_%s.dump",
		 timestamp);

	dump_file = fopen(filename, "w");
	if (!dump_file) {
		fprintf(stderr, "Failed to create debug dump file: %s\n", filename);
		return;
	}

	fprintf(dump_file, "=== PERFTEST DATA VALIDATION FAILURE DEBUG DUMP ===\n");
	fprintf(dump_file, "Timestamp: %s\n", ctime(&now));
	fprintf(dump_file, "QP Index: %d\n", qp_index);
	fprintf(dump_file, "Data Length: %u bytes\n", data_length);
	fprintf(dump_file, "Receive Offset: %u\n", recv_offset);
	fprintf(dump_file, "Validation Type: %s\n", validationFillStr[user_param->validation_fill]);
	if (user_param->validation_fill == VALIDATION_FILL_SERIAL) {
		fprintf(dump_file, "Data Start Value: %u\n", ctx->data_validation_hint);
	}
	fprintf(dump_file, "Validation Hint: %u\n", ctx->data_validation_hint);
	fprintf(dump_file, "\n");

	fprintf(dump_file, "=== DATA MISMATCHES ===\n");

	copy_buff = malloc(data_length);
	if (!copy_buff) {
		fprintf(stderr, "Failed to allocate memory for actual data buffer\n");
		fclose(dump_file);
		return;
	}

	ctx->memory->copy_buffer_to_host(copy_buff, (void*)actual_data_addr, data_length);

	fprintf(dump_file, "Offset   Expected    Actual\n");
	fprintf(dump_file, "------   --------    ------\n");

	for (i = 0; (uint32_t)i + 4 <= data_length; i += 4) {
		uint32_t exp_val = *(uint32_t*)((char*)expected_data_addr + i);
		uint32_t act_val = *(uint32_t*)((char*)copy_buff + i);

		if (exp_val != act_val) {
			fprintf(dump_file, "%06x   %08x    %08x\n",
			       i, ntohl(exp_val), ntohl(act_val));
		}
	}

	/* A length that is not a multiple of 4 leaves a tail; compare it by byte. */
	for (; (uint32_t)i < data_length; i++) {
		uint8_t exp_byte = ((uint8_t*)expected_data_addr)[i];
		uint8_t act_byte = ((uint8_t*)copy_buff)[i];

		if (exp_byte != act_byte)
			fprintf(dump_file, "%06x   %02x          %02x\n", i, exp_byte, act_byte);
	}

	if (user_param->dump_full_buffers) {
		full_actual_buf = malloc(ctx->buff_size);
		if (!full_actual_buf) {
			fprintf(stderr, "Failed to allocate memory for full buffer dump\n");
			fclose(dump_file);
			return;
		}

		ctx->memory->copy_buffer_to_host(full_actual_buf, ctx->buf[0], ctx->buff_size);
		fprintf(dump_file, "\n=== FULL EXPECTED DATA BUFFER (%llu bytes) ===\n",
			(unsigned long long)ctx->buff_size);
		write_buffer_to_file(ctx->validation_buf[0], dump_file, ctx->buff_size);
		fprintf(dump_file, "\n=== FULL ACTUAL DATA BUFFER (%llu bytes) ===\n",
			(unsigned long long)ctx->buff_size);
		write_buffer_to_file(full_actual_buf, dump_file, ctx->buff_size);
		free(full_actual_buf);
	}

	free(copy_buff);
	fclose(dump_file);

	fprintf(stderr, "Debug dump created: %s\n", filename);
}

int create_data_validation_reference_buffer(struct pingpong_context *ctx, struct perftest_parameters *user_param) {

	ctx->validation_buf[0] = malloc(ctx->buff_size);
	if (!ctx->validation_buf[0]) {
		return FAILURE;
	}

	generate_buffer_data(ctx, user_param, ctx->validation_buf[0]);

	for (int i = 1; i < user_param->num_of_qps; i++) {
		ctx->validation_buf[i] = ctx->validation_buf[0] + (i * INC(user_param->size, ctx->cache_line_size) * user_param->tx_depth);
	}

	return SUCCESS;
}


/******************************************************************************
 *
 ******************************************************************************/
int create_mr(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	int i;
	int mr_index = 0;

	if (user_param->has_payload_modification){
		if (create_payload(user_param)){
			return 1;
		}
	}

	/* create first MR */
	if (create_single_mr(ctx, user_param, 0)) {
		fprintf(stderr, "failed to create mr\n");
		return 1;
	}
	mr_index++;

	/* create the rest if needed, or copy the first one */
	for (i = 1; i < user_param->num_of_qps; i++) {
		if (user_param->mr_per_qp) {
			if (create_single_mr(ctx, user_param, i)) {
				fprintf(stderr, "failed to create mr\n");
				goto destroy_mr;
			}
			mr_index++;
		} else {
			ctx->mr[i] = ctx->mr[0];
			if (user_param->machine == CLIENT || !validation_is_sync(user_param->data_validation)) {
				// cppcheck-suppress arithOperationsOnVoidPointer
				ctx->buf[i] = ctx->buf[0] + (i*BUFF_SIZE(ctx->size, ctx->cycle_buffer));
			} else {
				// cppcheck-suppress arithOperationsOnVoidPointer
				ctx->buf[i] = ctx->buf[0] + (user_param->num_of_qps + i) * ctx->send_qp_buff_size;
			}
			if (ctx->mr_addr_offset)
				ctx->mr_addr_offset[i] = ctx->mr_addr_offset[0];
		}
	}

	return 0;

destroy_mr:
	for (i = 0; i < mr_index; i++) {
		ibv_dereg_mr(ctx->mr[i]);
		#ifdef HAVE_CC_UNPROTECTED_ALLOC
		if (user_param->use_cc_unprotected)
			ibv_free_buf(ctx->ibv_buf[i]);
		#endif
	}

	return FAILURE;
}

#ifdef HAVE_REG_MR_EX
/******************************************************************************
 *
 ******************************************************************************/
int create_dmah(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	struct ibv_dmah_init_attr attr;
	memset(&attr, 0, sizeof(attr));

	if (user_param->processing_hints != -1) {
		attr.ph = user_param->processing_hints;
		attr.comp_mask = IBV_DMAH_INIT_ATTR_MASK_PH;
	}

	if (user_param->tph_mem_type != -1) {
		attr.tph_mem_type = user_param->tph_mem_type;
		attr.comp_mask |= IBV_DMAH_INIT_ATTR_MASK_TPH_MEM_TYPE;
	}

	if (user_param->cpu_id != -1) {
		attr.cpu_id = user_param->cpu_id;
		attr.comp_mask |= IBV_DMAH_INIT_ATTR_MASK_CPU_ID;
	}

	ctx->dmah = ibv_alloc_dmah(ctx->context, &attr);

	if (!ctx->dmah) {
		fprintf(stderr, "Couldn't allocate DMAH: %d\n", errno);
		return FAILURE;
	}

	return SUCCESS;
}
#endif

static int device_disables_strong_ordered_write(struct ibv_context *context)
{
#ifdef HAVE_MLX5_DEVX
	uint32_t in[DEVX_ST_SZ_DW(query_hca_cap_in)]  = {};
	uint32_t out[DEVX_ST_SZ_DW(query_hca_cap_out)] = {};
	int ret;

	if (get_device_vendor(context) != MLNX_VENDOR_ID)
		return 0;

	DEVX_SET(query_hca_cap_in, in, opcode, MLX5_CMD_OP_QUERY_HCA_CAP);
	DEVX_SET(query_hca_cap_in, in, op_mod, HCA_CAP_OPMOD_GET_CUR);

	ret = mlx5dv_devx_general_cmd(context, in, sizeof(in), out,
				      sizeof(out));
	if (ret || DEVX_GET(query_hca_cap_out, out, status))
		return 0;

	return DEVX_GET(query_hca_cap_out, out,
			cmd_hca_cap.mkc_order_write_after_write_ro_only) ? 1 : 0;
#else
	(void)context;
	return 0;
#endif
}

/* Last-byte polling survives relaxed ordering only while the payload stays
 * inside one cache line, and only for a CPU poller. */
static int write_lat_ro_cacheline_ok(struct perftest_parameters *user_param)
{
	if (user_param->memory_type != MEMORY_HOST)
		return 0;

	/* size is already MAX_SIZE here, the sweep is capped after this check. */
	if (user_param->test_method == RUN_ALL)
		return 1;

	return user_param->size <= DEF_CACHE_LINE_SIZE;
}

/******************************************************************************
 *
 ******************************************************************************/
int verify_params_with_device_context(struct ibv_context *context,
				      struct perftest_parameters *user_param)
{
	enum ctx_device current_dev = ib_dev_name(context);
	if(user_param->use_event) {
		if(user_param->eq_num > context->num_comp_vectors) {
			fprintf(stderr, " Completion vector specified is invalid\n");
			fprintf(stderr, " Max completion vector = %d\n",
				context->num_comp_vectors - 1);
			return FAILURE;
		}
	}

	// those are devices supporting new post send
	if (current_dev != CONNECTIB &&
		current_dev != CONNECTX4 &&
		current_dev != CONNECTX4LX &&
		current_dev != CONNECTX5 &&
		current_dev != CONNECTX5EX &&
		current_dev != CONNECTX6 &&
		current_dev != CONNECTX6DX &&
		current_dev != CONNECTX6LX &&
		current_dev != CONNECTX7 &&
		current_dev != CONNECTX8 &&
		current_dev != CONNECTX9 &&
		current_dev != CONNECTX10 &&
		current_dev != MLX5GENVF &&
		current_dev != BLUEFIELD &&
		current_dev != BLUEFIELD2 &&
		current_dev != BLUEFIELD3 &&
		current_dev != BLUEFIELD4 &&
		current_dev != EFA &&
		current_dev != HNS &&
		current_dev != YUNSILICON_ANDES &&
		current_dev != YUNSILICON_DIAMOND&&
		current_dev != YUNSILICON_DIAMOND_NEXT)
	{
		if (!user_param->use_old_post_send)
		{
			user_param->use_old_post_send = 1;
		}
	}

	if (device_disables_strong_ordered_write(context)) {
		/* Device forbids strongly-ordered writes/mkeys (relaxed ordering forced). */
		if (user_param->verb == WRITE && user_param->tst == LAT) {
			if (!write_lat_ro_cacheline_ok(user_param)) {
				fprintf(stderr, RESULT_LINE);
				fprintf(stderr, "Write latency test is not supported on this device/fabric (relaxed ordering is forced).\n");
				fprintf(stderr, "Use write with immediate (--write_with_imm) instead.\n");
				fprintf(stderr, "Alternatively use host memory with a size of up to %d bytes, or -a to sweep up to it.\n",
					DEF_CACHE_LINE_SIZE);
				return FAILURE;
			}

			fprintf(stderr, "WARNING: relaxed ordering is forced, write latency assumes %d B cache line atomicity\n",
				DEF_CACHE_LINE_SIZE);

			/* Sweeps start at MAX_SIZE, cap so polling stays inside one line. */
			if (user_param->test_method == RUN_ALL)
				user_param->size = DEF_CACHE_LINE_SIZE;

			user_param->disable_pcir = 0;
			return SUCCESS;
		}

#ifdef HAVE_RO
		if (user_param->disable_pcir) {
#else
		{
#endif
			fprintf(stderr, RESULT_LINE);
			fprintf(stderr, " Disabling PCIe relaxed ordering is not supported on this device/fabric.\n");
			return FAILURE;
		}
	}

	return SUCCESS;
}

#if defined HAVE_OOO_ATTR
static int verify_ooo_settings(struct pingpong_context *ctx,
			       struct perftest_parameters *user_param)
{
	#ifdef HAVE_OOO_ATTR
	struct ibv_device_attr_ex attr = { };
	if (ibv_query_device_ex(ctx->context, NULL, &attr))
	#endif
		return FAILURE;

	if (user_param->connection_type == RC) {
		if (attr.ooo_caps.rc_caps == 0) {
			fprintf(stderr, " OOO unsupported by HCA on RC QP\n");
			return FAILURE;
		} else {
			return SUCCESS;
		}
	} else if (user_param->connection_type == XRC) {
		if (attr.ooo_caps.xrc_caps == 0) {
			fprintf(stderr, " OOO unsupported by HCA on XRC QP\n");
			return FAILURE;
		} else {
			return SUCCESS;
		}
	} else if (user_param->connection_type == UD) {
		if (attr.ooo_caps.ud_caps == 0) {
			fprintf(stderr, " OOO unsupported by HCA on UD QP\n");
			return FAILURE;
		} else {
			return SUCCESS;
		}

	#if HAVE_OOO_ATTR
	} else if (user_param->connection_type == UC) {
		if (attr.ooo_caps.uc_caps == 0) {
			fprintf(stderr, " OOO unsupported by HCA on UC QP\n");
			return FAILURE;
		} else {
			return SUCCESS;
		}
	#endif
	} else {
		return FAILURE;
	}
}
#endif

void check_bf_support(struct pingpong_context *ctx)
{
	if (get_device_vendor(ctx->context) != MLNX_VENDOR_ID)
		return;

	#ifdef HAVE_MLX5DV_BF_FLAG
	struct mlx5dv_context ctx_dv = {};

	/* Devices that cannot report DV capabilities (mlx4) say nothing about
	 * Blueflame, so stay quiet instead of warning about it. */
	if (!mlx5dv_query_device(ctx->context, &ctx_dv) &&
	    !(ctx_dv.flags & MLX5DV_CONTEXT_FLAGS_BLUEFLAME)) {
		fprintf(stderr, "Warning: Blueflame is not supported in the system\n");
		printf(RESULT_LINE);
	}
	#endif
}

int ctx_init(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	int i;
	int dct_only = (user_param->machine == SERVER && !(user_param->duplex || user_param->tst == LAT));
	int qp_index = 0, dereg_counter;
	#ifdef HAVE_MLX5DV
	int mkey_index = 0, dek_index = 0;
	#endif

	#if defined HAVE_OOO_ATTR
	if (user_param->use_ooo) {
		if (verify_ooo_settings(ctx, user_param) != SUCCESS) {
			fprintf(stderr, "Incompatible OOO settings\n");
			return FAILURE;
		}
	}
	#endif

	/* Allocating event channels if requested. */
	if (user_param->use_event) {
		ctx->send_channel = ibv_create_comp_channel(ctx->context);
		if (!ctx->send_channel) {
			fprintf(stderr, "Couldn't create send completion channel\n");
			return FAILURE;
		}

		ctx->recv_channel = ibv_create_comp_channel(ctx->context);
		if (!ctx->recv_channel) {
			fprintf(stderr, "Couldn't create receive completion channel\n");
			return FAILURE;
		}
	}

	/* Allocating the Protection domain. */
	ctx->pd = ibv_alloc_pd(ctx->context);
	if (!ctx->pd) {
		fprintf(stderr, "Couldn't allocate PD\n");
		goto comp_channel;
	}

	int need_parent_domain = 0;
	#ifdef HAVE_TD_API
	need_parent_domain |= user_param->no_lock;
	#endif
	#ifdef HAVE_CC_UNPROTECTED_ALLOC
	need_parent_domain |= user_param->use_cc_unprotected;
	#endif

	if (need_parent_domain) {
		struct ibv_parent_domain_init_attr pad_attr = {
			.pd = ctx->pd,
			.comp_mask = 0,
		};

		#ifdef HAVE_TD_API
		if (user_param->no_lock) {
			struct ibv_td_init_attr td_attr = {0};
			ctx->td = ibv_alloc_td(ctx->context, &td_attr);
			if (!ctx->td) {
				fprintf(stderr, "Couldn't allocate TD\n");
				goto pd;
			}
			pad_attr.td = ctx->td;
		}
		#endif

		#ifdef HAVE_CC_UNPROTECTED_ALLOC
		if (user_param->use_cc_unprotected) {
			pad_attr.comp_mask |= IBV_PARENT_DOMAIN_INIT_ATTR_ALLOW_CC_UNPROTECTED_ALLOC;
		}
		#endif

		ctx->pad = ibv_alloc_parent_domain(ctx->context, &pad_attr);
		if (!ctx->pad) {
			fprintf(stderr, "Couldn't allocate PAD\n");
			goto td;
		}
	} else {
		ctx->pad = ctx->pd;
	}


	#ifdef HAVE_AES_XTS
	if(user_param->aes_xts){
		struct mlx5dv_dek_init_attr dek_attr = {};
		struct mlx5dv_mkey_init_attr mkey_init_attr = {};

		ctx->dek_number = 0;
		dek_attr.key_size = MLX5DV_CRYPTO_KEY_SIZE_128;
		dek_attr.has_keytag = 0;
		dek_attr.key_purpose = MLX5DV_CRYPTO_KEY_PURPOSE_AES_XTS;
		dek_attr.pd = ctx->pd;
		dek_attr.opaque[0] = 0x11;
		mkey_init_attr.pd = ctx->pd;
		mkey_init_attr.create_flags = MLX5DV_MKEY_INIT_ATTR_FLAGS_INDIRECT |
		MLX5DV_MKEY_INIT_ATTR_FLAGS_CRYPTO;

		mkey_init_attr.max_entries = 1;
		for(i = 0; i < user_param->data_enc_keys_number; i++) {

			if (set_valid_dek(dek_attr.key, user_param)) {
				fprintf(stderr, "Failed to set dek\n");
				goto dek;
			}

			ctx->dek[i] = mlx5dv_dek_create(ctx->context, &dek_attr);

			if(!ctx->dek[i]) {
				fprintf(stderr, "Failed to create dek\n");
				goto dek;
			}

			dek_index++;
		}

		for(i = 0; i < user_param->num_of_qps; i++) {
			ctx->mkey[i] = mlx5dv_create_mkey(&mkey_init_attr);

			if(!ctx->mkey[i]) {
				fprintf(stderr, "Failed to create mkey\n");
				goto mkey;
			}

			mkey_index++;
		}
	}
	#endif

	#ifdef HAVE_SIG_OFFLOAD
	if(user_param->sig_offload){
		struct mlx5dv_mkey_init_attr mkey_init_attr = {};
		mkey_init_attr.pd = ctx->pd;
		mkey_init_attr.max_entries = 1;
		mkey_init_attr.create_flags = MLX5DV_MKEY_INIT_ATTR_FLAGS_INDIRECT |
					MLX5DV_MKEY_INIT_ATTR_FLAGS_BLOCK_SIGNATURE;

		if (!is_sig_offload_supported(ctx->context)) {
			fprintf(stderr, "T10DIF signature offload is not supported by the device\n");
			goto mkey;
		}

		for(i = 0; i < user_param->num_of_qps; i++) {
			ctx->mkey[i] = mlx5dv_create_mkey(&mkey_init_attr);

			if(!ctx->mkey[i]) {
				fprintf(stderr, "Failed to create mkey\n");
				goto mkey;
			}

			mkey_index++;
		}

		set_sig_domain(ctx);
	}
	#endif

	if (ctx->memory->init(ctx->memory)) {
		fprintf(stderr, "Failed to init memory\n");
		goto mkey;
	}

	#ifdef HAVE_REG_MR_EX
	if (user_param->tph_mem_type != -1 || user_param->processing_hints != -1) {
		if (create_dmah(ctx, user_param)) {
			fprintf(stderr, "Failed to create DMAH\n");
			goto mkey;
		}
	}
	#endif

	if (create_mr(ctx, user_param)) {
		fprintf(stderr, "Failed to create MR\n");
		goto dmah;
	}

	if (create_cqs(ctx, user_param)) {
		fprintf(stderr, "Failed to create CQs\n");
		goto mr;

	}

	#ifdef HAVE_XRCD
	if (user_param->use_xrc) {

		if (ctx_xrcd_create(ctx,user_param)) {
			fprintf(stderr, "Couldn't create XRC resources\n");
			goto cqs;
		}

		if (ctx_xrc_srq_create(ctx,user_param)) {
			fprintf(stderr, "Couldn't create SRQ XRC resources\n");
			goto xrcd;
		}
	}
	#endif

	if (user_param->use_srq && user_param->connection_type == DC &&
			(user_param->tst == LAT ||
			user_param->machine == SERVER ||
			user_param->duplex == ON))
	{
		struct ibv_srq_init_attr_ex attr;
			memset(&attr, 0, sizeof(attr));
		attr.comp_mask = IBV_SRQ_INIT_ATTR_TYPE | IBV_SRQ_INIT_ATTR_PD;
		attr.attr.max_wr = user_param->rx_depth;
		attr.attr.max_sge = 1;
		attr.pd = ctx->pad;

		attr.srq_type = IBV_SRQT_BASIC;
		ctx->srq = ibv_create_srq_ex(ctx->context, &attr);
		if (!ctx->srq)  {
			fprintf(stderr, "Couldn't create SRQ\n");
			goto xrc_srq;
		}
	}

	if (user_param->use_srq && user_param->connection_type != DC &&
			!user_param->use_xrc && (user_param->tst == LAT ||
			user_param->machine == SERVER || user_param->duplex == ON)) {

		struct ibv_srq_init_attr attr = {
			.attr = {
				/* when using sreq, rx_depth sets the max_wr */
				.max_wr  = user_param->rx_depth,
				.max_sge = 1
			}
		};
		ctx->srq = ibv_create_srq(ctx->pad, &attr);
		if (!ctx->srq)  {
			fprintf(stderr, "Couldn't create SRQ\n");
			goto xrcd;
		}
	}

	/*
	* QPs creation in RDMA CM flow will be done separately.
	* Unless, the function called with RDMA CM connection contexts,
	* need to verify the call with the existence of ctx->cm_id.
	*/
	if (!(user_param->work_rdma_cm == OFF || ctx->cm_id))
		return SUCCESS;

	for (i=0; i < user_param->num_of_qps; i++) {
		if (create_qp_main(ctx, user_param, i)) {
			fprintf(stderr, "Failed to create QP.\n");
			goto qps;
		}

		if (user_param->work_rdma_cm == OFF) {
			modify_qp_to_init(ctx, user_param, i);
		} else if (validation_is_async(user_param->data_validation)) {
			struct ibv_qp_attr attr = {0};
			int flags = IBV_QP_ACCESS_FLAGS;
			attr.qp_access_flags = IBV_ACCESS_REMOTE_ATOMIC;
			if (user_param->verb == WRITE)
				attr.qp_access_flags |= IBV_ACCESS_REMOTE_WRITE;
			attr.qp_access_flags |= IBV_ACCESS_REMOTE_READ;

			if (ibv_modify_qp(ctx->qp[i], &attr, flags)) {
				fprintf(stderr, "Failed to add DV access flags to rdma_cm QP %d\n", i);
				goto qps;
			}
		}

		qp_index++;
	}

	return SUCCESS;


qps:
	for(i = 0; i < qp_index; i++){
		ibv_destroy_qp(ctx->qp[i]);
	}

	if (user_param->use_srq && (user_param->tst == LAT ||
			user_param->machine == SERVER || user_param->duplex == ON))
		ibv_destroy_srq(ctx->srq);

xrcd: __attribute__((unused))
	#ifdef HAVE_XRCD
	if (user_param->use_xrc)
		ibv_close_xrcd(ctx->xrc_domain);

xrc_srq:
	if (user_param->use_xrc)
		ibv_destroy_srq(ctx->srq);
	#endif
// cppcheck-suppress unusedLabelConfiguration
cqs:
	ibv_destroy_cq(ctx->send_cq);

	if (has_recv_comp(user_param->verb) || (user_param->connection_type == DC && !dct_only)) {
		ibv_destroy_cq(ctx->recv_cq);
	}

mr:
	dereg_counter = (user_param->mr_per_qp) ? user_param->num_of_qps : 1;

	for (i = 0; i < dereg_counter; i++) {
		ibv_dereg_mr(ctx->mr[i]);
		#ifdef HAVE_CC_UNPROTECTED_ALLOC
		if (user_param->use_cc_unprotected)
			ibv_free_buf(ctx->ibv_buf[i]);
		#endif
	}

dmah:
#ifdef HAVE_REG_MR_EX
	if(ctx->dmah) {
		ibv_dealloc_dmah(ctx->dmah);
	}
#endif

mkey:
	#ifdef HAVE_AES_XTS
	if(user_param->aes_xts)
		for (i = 0; i < mkey_index; i++)
			mlx5dv_destroy_mkey(ctx->mkey[i]);
	#endif
	#ifdef HAVE_SIG_OFFLOAD
	if(user_param->sig_offload)
		for (i = 0; i < mkey_index; i++)
			mlx5dv_destroy_mkey(ctx->mkey[i]);
	#endif

#ifdef HAVE_AES_XTS
dek:
	if(user_param->aes_xts)
		for (i = 0; i < dek_index; i++)
			mlx5dv_dek_destroy(ctx->dek[i]);
#endif

	if (ctx->pad && ctx->pad != ctx->pd)
		ibv_dealloc_pd(ctx->pad);

td:
#ifdef HAVE_TD_API
	if (user_param->no_lock && ctx->td)
		ibv_dealloc_td(ctx->td);
#endif
pd:
	ibv_dealloc_pd(ctx->pd);
	ctx->pd = NULL;

comp_channel:
	if (user_param->use_event) {
		ibv_destroy_comp_channel(ctx->send_channel);
		ibv_destroy_comp_channel(ctx->recv_channel);
		ctx->send_channel = NULL;
		ctx->recv_channel = NULL;
	}

	return FAILURE;
}

int modify_qp_to_init(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, int qp_index)
{
	if (ctx_modify_qp_to_init(ctx->qp[qp_index], user_param,
		qp_index)) {
		fprintf(stderr, "Failed to modify QP to INIT\n");
		return FAILURE;
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
int create_reg_qp_main(struct pingpong_context *ctx,
				struct perftest_parameters *user_param,
				int i)
{
	if (user_param->use_xrc) {
		#ifdef HAVE_XRCD
		ctx->qp[i] = ctx_xrc_qp_create(ctx, user_param, i);
		#endif
	} else {
		ctx->qp[i] = ctx_qp_create(ctx, user_param, i);
	}

	if (ctx->qp[i] == NULL) {
		fprintf(stderr, "Unable to create QP.\n");
		return FAILURE;
	}
	#ifdef HAVE_IBV_WR_API
	if (!user_param->use_old_post_send) {
		ctx->qpx[i] = ibv_qp_to_qp_ex(ctx->qp[i]);
		#ifdef HAVE_MLX5DV
		if (user_param->connection_type == DC)
		{
			ctx->dv_qp[i] = mlx5dv_qp_ex_from_ibv_qp_ex(ctx->qpx[i]);
		}
		#ifdef HAVE_AES_XTS
		if (user_param->aes_xts){
			ctx->dv_qp[i] = mlx5dv_qp_ex_from_ibv_qp_ex(ctx->qpx[i]);
		}
		#endif
		#ifdef HAVE_SIG_OFFLOAD
		if (user_param->sig_offload) {
			ctx->dv_qp[i] = mlx5dv_qp_ex_from_ibv_qp_ex(ctx->qpx[i]);
		}
		#endif
		#endif
	}
	#endif

	return SUCCESS;
}

int create_qp_main(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, int i)
{
	int ret;
	ret = create_reg_qp_main(ctx, user_param, i);
	return ret;
}

#if defined(HAVE_IBV_WR_API) && defined(HAVE_MLX5DV) && defined(HAVE_OOO_RECV_WRS)
static int enhanced_reorder_eligible(struct ibv_context *context,
				     struct perftest_parameters *user_param)
{
	if (user_param->no_enhanced_reorder)
		return 0;

	if (user_param->connection_type == UD || user_param->connection_type == UC ||
	    user_param->connection_type == RawEth)
		return 0;

	// OOO_RECV_WRS is not supported by non-mlnx devices
	return get_device_vendor(context) == MLNX_VENDOR_ID;
}
#endif

struct ibv_qp* ctx_qp_create(struct pingpong_context *ctx,
		struct perftest_parameters *user_param, int qp_index)
{
	struct ibv_qp* qp = NULL;
	int dc_num_of_qps = user_param->num_of_qps / 2;
	int recv_depth = ctx->active_recv_qps && qp_index < ctx->active_recv_qps ?
			 ctx->rposted : user_param->rx_depth;

	int is_dc_server_side = 0;
	struct ibv_qp_init_attr attr;
	memset(&attr, 0, sizeof(struct ibv_qp_init_attr));
	struct ibv_qp_cap *qp_cap = &attr.cap;

	#ifdef HAVE_IBV_WR_API
	enum ibv_wr_opcode opcode;
	struct ibv_qp_init_attr_ex attr_ex;
	memset(&attr_ex, 0, sizeof(struct ibv_qp_init_attr_ex));
	#ifdef HAVE_MLX5DV
	struct mlx5dv_qp_init_attr attr_dv;
	memset(&attr_dv, 0, sizeof(attr_dv));
	#ifdef HAVE_OOO_RECV_WRS
	struct mlx5dv_context ctx_dv;
	memset(&ctx_dv, 0, sizeof(ctx_dv));
	#endif
	#endif
	#ifdef HAVE_SRD
	struct efadv_qp_init_attr efa_attr = {};
	#endif
	#endif
	#ifdef HAVE_HNSDV
	struct hnsdv_qp_init_attr hns_attr = {};
	#endif

	attr.send_cq = ctx->send_cq;
	attr.recv_cq = has_recv_comp(user_param->verb) ? ctx->recv_cq : ctx->send_cq;

	is_dc_server_side = ((!(user_param->duplex || user_param->tst == LAT) &&
						  (user_param->machine == SERVER)) ||
						 ((user_param->duplex || user_param->tst == LAT) &&
						  (qp_index >= dc_num_of_qps)));

	attr.cap.max_inline_data = user_param->inline_size;
	if (!(user_param->connection_type == DC &&
			is_dc_server_side)) {
		attr.cap.max_send_wr  = (validation_is_async(user_param->data_validation)) ? user_param->tx_depth * 3 : user_param->tx_depth;
		attr.cap.max_send_sge = MAX_SEND_SGE;
	}

	if (user_param->use_srq &&
			(user_param->tst == LAT ||
			 user_param->machine == SERVER ||
			 user_param->duplex == ON)) {
		attr.srq = ctx->srq;
		if (user_param->connection_type != DC) {
			attr.cap.max_recv_wr  = 0;
			attr.cap.max_recv_sge = 0;
		}
	} else {
		attr.srq = NULL;
		if (user_param->connection_type != DC) {
			attr.cap.max_recv_wr  = recv_depth;
			attr.cap.max_recv_sge = MAX_RECV_SGE;
		}
	}

	switch (user_param->connection_type) {

		case RC : attr.qp_type = IBV_QPT_RC; break;
		case UC : attr.qp_type = IBV_QPT_UC; break;
		case UD : attr.qp_type = IBV_QPT_UD; break;
		#ifdef HAVE_IBV_WR_API
		case DC : attr.qp_type = IBV_QPT_DRIVER; break;
		#endif
		#ifdef HAVE_RAW_ETH
		case RawEth : attr.qp_type = IBV_QPT_RAW_PACKET; break;
		#endif
		#ifdef HAVE_SRD
		case SRD: attr.qp_type = IBV_QPT_DRIVER; break;
		#endif
		default:  fprintf(stderr, "Unknown connection type \n");
			  return NULL;
	}

	#ifdef HAVE_IBV_WR_API
	if (user_param->verb == ATOMIC) {
		opcode = opcode_atomic_array[user_param->atomicType];
		if(0);
		else if (opcode == IBV_WR_ATOMIC_FETCH_AND_ADD)
			attr_ex.send_ops_flags |= IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD;
		else if (opcode == IBV_WR_ATOMIC_CMP_AND_SWP)
			attr_ex.send_ops_flags |= IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP;
	}
	else {
		opcode = opcode_verbs_array[user_param->verb];
		if(0);
		else if (opcode == IBV_WR_SEND)
			attr_ex.send_ops_flags |= IBV_QP_EX_WITH_SEND;
		else if (opcode == IBV_WR_SEND_WITH_IMM)
			attr_ex.send_ops_flags |= IBV_QP_EX_WITH_SEND_WITH_IMM;
		else if (opcode == IBV_WR_RDMA_WRITE)
			attr_ex.send_ops_flags |= IBV_QP_EX_WITH_RDMA_WRITE;
		else if (opcode == IBV_WR_RDMA_WRITE_WITH_IMM)
			attr_ex.send_ops_flags |= IBV_QP_EX_WITH_RDMA_WRITE_WITH_IMM;
		else if (opcode == IBV_WR_RDMA_READ)
			attr_ex.send_ops_flags |= IBV_QP_EX_WITH_RDMA_READ;

		if (validation_is_async(user_param->data_validation)) {
			attr_ex.send_ops_flags |= IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD;
		}
	}

	attr_ex.pd = ctx->pad;

	attr_ex.comp_mask |= IBV_QP_INIT_ATTR_SEND_OPS_FLAGS | IBV_QP_INIT_ATTR_PD;
	attr_ex.send_cq = attr.send_cq;
	attr_ex.recv_cq = attr.recv_cq;
	attr_ex.cap.max_send_wr = attr.cap.max_send_wr;
	attr_ex.cap.max_send_sge = attr.cap.max_send_sge;
	attr_ex.qp_type = attr.qp_type;
	attr_ex.srq = attr.srq;
	attr_ex.cap.max_inline_data = attr.cap.max_inline_data;
	attr_ex.cap.max_recv_wr  = attr.cap.max_recv_wr;
	attr_ex.cap.max_recv_sge = attr.cap.max_recv_sge;
	#endif

	if (user_param->work_rdma_cm) {
		#ifdef HAVE_IBV_WR_API
		if (!user_param->use_old_post_send)
		{
			if (rdma_create_qp_ex(ctx->cm_id, &attr_ex))
			{
				fprintf(stderr, "Couldn't create rdma new QP - %s\n", strerror(errno));
			}
			else
			{
				qp = ctx->cm_id->qp;
			}
		}
		else
		#endif
			if (rdma_create_qp(ctx->cm_id, ctx->pd, &attr))
			{
				fprintf(stderr, "Couldn't create rdma old QP - %s\n", strerror(errno));
			}
			else
			{
				qp = ctx->cm_id->qp;
			}

	} else if (user_param->connection_type == SRD) {
		#ifdef HAVE_SRD
		#ifdef HAVE_IBV_WR_API
		efa_attr.driver_qp_type = EFADV_QP_DRIVER_TYPE_SRD;
		#ifdef HAVE_SRD_WITH_UNSOLICITED_WRITE_RECV
		if (user_param->use_unsolicited_write)
			efa_attr.flags |= EFADV_QP_FLAGS_UNSOLICITED_WRITE_RECV;
		#endif
		#ifdef HAVE_SRD_QP_SL
		efa_attr.sl = user_param->sl;
		#endif
		#ifdef HAVE_SRD_WRITE_INLINE
		if ((user_param->verb == WRITE || user_param->verb == WRITE_IMM) && user_param->inline_size) {
			efa_attr.flags |= EFADV_QP_FLAGS_INLINE_WRITE;
		}
		#endif

		qp = efadv_create_qp_ex(ctx->context, &attr_ex,
					&efa_attr, sizeof(efa_attr));
		#else
		qp = efadv_create_driver_qp(ctx->pd, &attr,
					    EFADV_QP_DRIVER_TYPE_SRD);
		#endif
		#endif
	} else {
		#ifdef HAVE_IBV_WR_API
		#ifdef HAVE_MLX5DV
		#ifdef HAVE_OOO_RECV_WRS
		if (enhanced_reorder_eligible(ctx->context, user_param)) {
			ctx_dv.comp_mask = MLX5DV_CONTEXT_MASK_OOO_RECV_WRS;

			/* No DV capabilities: leave enhanced reorder off rather
			 * than failing QP creation. */
			if (!mlx5dv_query_device(ctx->context, &ctx_dv) &&
			    (ctx_dv.comp_mask & MLX5DV_CONTEXT_MASK_OOO_RECV_WRS)) {
				if ((user_param->connection_type == RC && ctx_dv.ooo_recv_wrs_caps.max_rc < user_param->rx_depth) ||
				(user_param->connection_type == DC && ctx_dv.ooo_recv_wrs_caps.max_dct < user_param->rx_depth))
				{
					fprintf(stderr, "RX Depth=%d  must not exceed the maximal OOO receive WR's\n", user_param->rx_depth);
					return NULL;
					}
				user_param->use_enhanced_reorder = ON;
				attr_dv.create_flags |= MLX5DV_QP_CREATE_OOO_DP;
				attr_dv.comp_mask |= MLX5DV_QP_INIT_ATTR_MASK_QP_CREATE_FLAGS;
			}
		}
		#endif
		#endif
		if (!user_param->use_old_post_send)
		{
			#ifdef HAVE_MLX5DV
			if (user_param->connection_type == DC)
			{
				attr_dv.comp_mask |= MLX5DV_QP_INIT_ATTR_MASK_DC;

				if (is_dc_server_side)
				{
					attr_ex.srq = ctx->srq;
					attr_dv.dc_init_attr.dc_type = MLX5DV_DCTYPE_DCT;
					attr_dv.dc_init_attr.dct_access_key = DC_KEY;
					attr_ex.comp_mask &= ~IBV_QP_INIT_ATTR_SEND_OPS_FLAGS;
				}
				else
				{
					attr_dv.dc_init_attr.dc_type = MLX5DV_DCTYPE_DCI;
					attr_dv.create_flags |= MLX5DV_QP_CREATE_DISABLE_SCATTER_TO_CQE;
					attr_dv.comp_mask |= MLX5DV_QP_INIT_ATTR_MASK_QP_CREATE_FLAGS;
					attr_ex.comp_mask |= IBV_QP_INIT_ATTR_SEND_OPS_FLAGS;
					#ifdef HAVE_DCS
					if (user_param->log_dci_streams) {
						attr_dv.comp_mask |= MLX5DV_QP_INIT_ATTR_MASK_DCI_STREAMS;
						attr_dv.dc_init_attr.dci_streams.log_num_concurent = user_param->log_dci_streams;
					}
					#endif
				}
				qp = mlx5dv_create_qp(ctx->context, &attr_ex, &attr_dv);
			}
			#ifdef HAVE_AES_XTS
			else if (user_param->aes_xts) {
				attr_ex.cap.max_send_wr = user_param->tx_depth * 2;
				attr_ex.cap.max_inline_data = AES_XTS_INLINE;
				attr_dv.comp_mask = MLX5DV_QP_INIT_ATTR_MASK_SEND_OPS_FLAGS;
				attr_dv.send_ops_flags = MLX5DV_QP_EX_WITH_MKEY_CONFIGURE;
				attr_dv.create_flags |= MLX5DV_QP_CREATE_DISABLE_SCATTER_TO_CQE;
				qp = mlx5dv_create_qp(ctx->context, &attr_ex, &attr_dv);
			}
			#endif // HAVE_AES_XTS
			#ifdef HAVE_SIG_OFFLOAD
			else if (user_param->sig_offload) {
				/* 1 RDMA + 1 UMR + 1 SET_PSV */
				attr_ex.cap.max_send_wr = user_param->tx_depth * 3;
				attr_ex.cap.max_inline_data = 512;
				attr_dv.comp_mask = MLX5DV_QP_INIT_ATTR_MASK_SEND_OPS_FLAGS;
				attr_dv.send_ops_flags = MLX5DV_QP_EX_WITH_MKEY_CONFIGURE;
				attr_dv.create_flags |= MLX5DV_QP_CREATE_DISABLE_SCATTER_TO_CQE;
				qp = mlx5dv_create_qp(ctx->context, &attr_ex, &attr_dv);
			}
			#endif // HAVE_AES_XTS
			#ifdef HAVE_OOO_RECV_WRS
			else if (ctx_dv.comp_mask & MLX5DV_CONTEXT_MASK_OOO_RECV_WRS) {
				qp = mlx5dv_create_qp(ctx->context, &attr_ex, &attr_dv);
			}
			#endif
			else
			#endif // HAVE_MLX5DV
			#ifdef HAVE_HNSDV
			if (user_param->congest_type) {
				hns_attr.comp_mask = HNSDV_QP_INIT_ATTR_MASK_QP_CONGEST_TYPE;
				hns_attr.congest_type = user_param->congest_type;
				qp = hnsdv_create_qp(ctx->context, &attr_ex, &hns_attr);
			}
			else
			#endif //HAVE_HNSDV
				qp = ibv_create_qp_ex(ctx->context, &attr_ex);
		}
		#if defined(HAVE_MLX5DV) && defined(HAVE_OOO_RECV_WRS)
		/* old post-send path with OOO (enhanced reorder) requested */
		else if (attr_dv.create_flags & MLX5DV_QP_CREATE_OOO_DP)
		{
			/* keep old post-send semantics: plain QP, no wr-API ops */
			attr_ex.comp_mask &= ~IBV_QP_INIT_ATTR_SEND_OPS_FLAGS;
			qp = mlx5dv_create_qp(ctx->context, &attr_ex, &attr_dv);
		}
		#endif
		else
		#endif // HAVE_IBV_WR_API
			qp = ibv_create_qp(ctx->pad, &attr);
	}

	if (qp == NULL && errno == ENOMEM) {
		fprintf(stderr, "Requested QP size might be too big. Try reducing TX depth and/or inline size.\n");
		fprintf(stderr, "Current TX depth is %d and inline size is %d .\n", user_param->tx_depth, user_param->inline_size);
	}

	#ifdef HAVE_IBV_WR_API
	if (!user_param->use_old_post_send)
		qp_cap = &attr_ex.cap;
	#if defined(HAVE_MLX5DV) && defined(HAVE_OOO_RECV_WRS)
	else if (attr_dv.create_flags & MLX5DV_QP_CREATE_OOO_DP)
		qp_cap = &attr_ex.cap;
	#endif
	#endif

	if (user_param->inline_size > qp_cap->max_inline_data) {
		printf("  Actual inline-size(%d) < requested inline-size(%d)\n",
			qp_cap->max_inline_data, user_param->inline_size);
		user_param->inline_size = qp_cap->max_inline_data;
	}

	return qp;
}

/******************************************************************************
 *
 ******************************************************************************/
int ctx_modify_qp_to_init(struct ibv_qp *qp,struct perftest_parameters *user_param, int qp_index)
{
	int num_of_qps = user_param->num_of_qps;
	int num_of_qps_per_port = user_param->num_of_qps / 2;

	struct ibv_qp_attr attr;
	int flags = IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT;
	int is_dc_server_side = 0;

	int ret = 0;

	memset(&attr, 0, sizeof(struct ibv_qp_attr));
	attr.qp_state        = IBV_QPS_INIT;
	attr.pkey_index      = user_param->pkey_index;

	if ((user_param->connection_type == DC || user_param->use_xrc) && (user_param->duplex || user_param->tst == LAT)) {
		num_of_qps /= 2;
		num_of_qps_per_port = num_of_qps / 2;
	}

	is_dc_server_side = ((!(user_param->duplex || user_param->tst == LAT) &&
						 (user_param->machine == SERVER)) ||
						 ((user_param->duplex || user_param->tst == LAT) &&
						 (qp_index >= num_of_qps)));

	if (user_param->dualport==ON) {
		static int portindex=0;  /* for dual-port support */
		if (portindex % num_of_qps < num_of_qps_per_port) {
			attr.port_num = user_param->ib_port;
			user_param->port_by_qp[portindex] = 0;
		} else {
			attr.port_num = user_param->ib_port2;
			user_param->port_by_qp[portindex] = 1;
		}
		portindex++;

	} else {
		attr.port_num = user_param->ib_port;
	}

	if (user_param->connection_type == RawEth) {
		flags = IBV_QP_STATE | IBV_QP_PORT;

	} else if (user_param->connection_type == UD || user_param->connection_type == SRD) {
		attr.qkey = DEFF_QKEY;
		flags |= IBV_QP_QKEY;
	} else if (!(user_param->connection_type == DC &&
			!is_dc_server_side)) {
		switch (user_param->verb) {
			case ATOMIC: attr.qp_access_flags = IBV_ACCESS_REMOTE_ATOMIC; break;
			case READ  :
					attr.qp_access_flags = IBV_ACCESS_REMOTE_READ;
					if (validation_is_async(user_param->data_validation)) {
						attr.qp_access_flags |= IBV_ACCESS_REMOTE_ATOMIC;  /* For FETCH_AND_ADD */
					}
					break;
			case WRITE_IMM:
			case WRITE :
				    attr.qp_access_flags = IBV_ACCESS_REMOTE_WRITE;
					 if (validation_is_async(user_param->data_validation)) {
						attr.qp_access_flags |= IBV_ACCESS_REMOTE_ATOMIC | IBV_ACCESS_REMOTE_READ;
					 }
					 break;
			case SEND_IMM:
			case SEND  : attr.qp_access_flags = IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_LOCAL_WRITE; break;
			default: break;
		}
		flags |= IBV_QP_ACCESS_FLAGS;
	}
	ret = ibv_modify_qp(qp, &attr, flags);

	if (ret) {
		fprintf(stderr, "Failed to modify QP to INIT, ret=%d\n",ret);
		return 1;
	}
	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
static int ctx_modify_qp_to_rtr(struct ibv_qp *qp,
		struct ibv_qp_attr *attr,
		struct perftest_parameters *user_param,
		struct pingpong_dest *dest,
		struct pingpong_dest *my_dest,
		int qp_index)
{
	int num_of_qps = user_param->num_of_qps;
	int num_of_qps_per_port = user_param->num_of_qps / 2;
	int is_dc_server_side = 0;
	int flags = IBV_QP_STATE;
	int ooo_flags = 0;

	attr->qp_state = IBV_QPS_RTR;
	attr->ah_attr.src_path_bits = 0;

	/* in xrc with bidirectional,
	 * there are send qps and recv qps. the actual number of send/recv qps
	 * is num_of_qps / 2.
	 */
	if ((user_param->connection_type == DC || user_param->use_xrc) && (user_param->duplex || user_param->tst == LAT)) {
		num_of_qps /= 2;
		num_of_qps_per_port = num_of_qps / 2;
	}
	is_dc_server_side = ((!(user_param->duplex || user_param->tst == LAT) &&
						 (user_param->machine == SERVER)) ||
						  ((user_param->duplex || user_param->tst == LAT) &&
						 (qp_index >= num_of_qps)));
	/* first half of qps are for ib_port and second half are for ib_port2
	 * in xrc with bidirectional, the first half of qps are xrc_send qps and
	 * the second half are xrc_recv qps. the first half of the send/recv qps
	 * are for ib_port1 and the second half are for ib_port2
	 */
	if (user_param->dualport == ON && (qp_index % num_of_qps >= num_of_qps_per_port))
		attr->ah_attr.port_num = user_param->ib_port2;
	else
		attr->ah_attr.port_num = user_param->ib_port;

	if (user_param->connection_type != RawEth) {
		attr->ah_attr.dlid = (user_param->dlid) ? user_param->dlid : dest->lid;
		attr->ah_attr.sl = user_param->sl;

		if (((attr->ah_attr.port_num == user_param->ib_port) && (user_param->gid_index == DEF_GID_INDEX))
				|| ((attr->ah_attr.port_num == user_param->ib_port2) && (user_param->gid_index2 == DEF_GID_INDEX) && user_param->dualport)) {

			attr->ah_attr.is_global = 0;
		} else {

			attr->ah_attr.is_global  = 1;
			attr->ah_attr.grh.dgid = dest->gid;
			attr->ah_attr.grh.sgid_index = (attr->ah_attr.port_num == user_param->ib_port) ? user_param->gid_index : user_param->gid_index2;
			attr->ah_attr.grh.hop_limit = 0xFF;
			attr->ah_attr.grh.traffic_class = user_param->traffic_class;
			if (user_param->flow_label) {
				attr->ah_attr.grh.flow_label = user_param->flow_label[user_param->flow_label[1] % user_param->flow_label[0] + 2];
				user_param->flow_label[1] = user_param->flow_label[1] + 1;
			}
		}
		if (user_param->connection_type != UD && user_param->connection_type != SRD) {
			if (user_param->connection_type == DC) {
				attr->path_mtu = user_param->curr_mtu;
				flags |= IBV_QP_AV | IBV_QP_PATH_MTU;
				if (is_dc_server_side)
				{
					attr->min_rnr_timer = MIN_RNR_TIMER;
					flags |= IBV_QP_MIN_RNR_TIMER;
				} //DCT
			}
			else {
				attr->path_mtu = user_param->curr_mtu;
				attr->dest_qp_num = dest->qpn;
				attr->rq_psn = dest->psn;

				flags |= (IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN);

				if (user_param->connection_type == RC || user_param->connection_type == XRC) {

					attr->max_dest_rd_atomic = my_dest->out_reads;
					attr->min_rnr_timer = MIN_RNR_TIMER;
					flags |= (IBV_QP_MIN_RNR_TIMER | IBV_QP_MAX_DEST_RD_ATOMIC);
				}
			}
		}
	}
	else if (user_param->raw_qos) {
		attr->ah_attr.sl = user_param->sl;
		flags |= IBV_QP_AV;
	}

	#ifdef HAVE_OOO_ATTR
		ooo_flags |= IBV_QP_OOO_RW_DATA_PLACEMENT;
	#endif

	if (user_param->use_ooo)
		flags |= ooo_flags;
	return ibv_modify_qp(qp, attr, flags);
}

/******************************************************************************
 *
 ******************************************************************************/
static int ctx_modify_qp_to_rts(struct ibv_qp *qp,
		struct ibv_qp_attr *attr,
		struct perftest_parameters *user_param,
		struct pingpong_dest *dest,
		struct pingpong_dest *my_dest)
{
	int flags = IBV_QP_STATE;

	attr->qp_state = IBV_QPS_RTS;

	if (user_param->connection_type != RawEth) {

		flags |= IBV_QP_SQ_PSN;
		attr->sq_psn = my_dest->psn;

		if (user_param->connection_type == DC ||
			user_param->connection_type == RC ||
			user_param->connection_type == XRC) {

			attr->timeout   = user_param->qp_timeout;
			attr->retry_cnt = 7;
			attr->rnr_retry = 7;
			attr->max_rd_atomic  = dest->out_reads;
			flags |= (IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC);
		}
	}

	#ifdef HAVE_PACKET_PACING
	if (user_param->rate_limit_type == PP_RATE_LIMIT) {
		attr->rate_limit = user_param->rate_limit;
		flags |= IBV_QP_RATE_LIMIT;
	}
	#endif

	return ibv_modify_qp(qp, attr, flags);
}

/******************************************************************************
 *
 ******************************************************************************/
int ctx_connect(struct pingpong_context *ctx,
		struct pingpong_dest *dest,
		struct perftest_parameters *user_param,
		struct pingpong_dest *my_dest)
{
	int i;
	struct ibv_qp_attr attr;
	int xrc_offset = 0;

	if((user_param->use_xrc || user_param->connection_type == DC) && (user_param->duplex || user_param->tst == LAT)) {
		xrc_offset = user_param->num_of_qps / 2;
	}
	for (i=0; i < user_param->num_of_qps; i++) {


		memset(&attr, 0, sizeof attr);

		if (user_param->rate_limit_type == HW_RATE_LIMIT)
			attr.ah_attr.static_rate = user_param->valid_hw_rate_limit_index;

		#if defined (HAVE_PACKET_PACING)
		if (user_param->rate_limit_type == PP_RATE_LIMIT) {
			if (check_packet_pacing_support(ctx) == FAILURE) {
				fprintf(stderr, "Packet Pacing isn't supported.\n");
				return FAILURE;
			}
		}
		#endif

		if ((i >= xrc_offset) && (user_param->use_xrc || user_param->connection_type == DC) && (user_param->duplex || user_param->tst == LAT))
			xrc_offset = -1*xrc_offset;


		if(ctx_modify_qp_to_rtr(ctx->qp[i], &attr, user_param, &dest[xrc_offset + i], &my_dest[i], i)) {
			fprintf(stderr, "Failed to modify QP %d to RTR\n",ctx->qp[i]->qp_num);
			return FAILURE;
		}
		if (user_param->connection_type == DC) {
			if ( ((!(user_param->duplex || user_param->tst == LAT) && (user_param->machine == SERVER) )
				|| ((user_param->duplex || user_param->tst == LAT) && (i >= user_param->num_of_qps/2)))) {
				continue;
			}
		}
		if (user_param->tst == LAT || user_param->machine == CLIENT || user_param->duplex) {
			if(ctx_modify_qp_to_rts(ctx->qp[i], &attr, user_param, &dest[xrc_offset + i], &my_dest[i])) {
				fprintf(stderr, "Failed to modify QP to RTS\n");
				return FAILURE;
			}
		}

		if (((user_param->connection_type == UD || user_param->connection_type == DC || user_param->connection_type == SRD) &&
				(user_param->tst == LAT || user_param->machine == CLIENT || user_param->duplex)) ||
				(user_param->connection_type == SRD && (user_param->verb == READ || user_param->verb == WRITE ||
									user_param->verb == WRITE_IMM))) {

			ctx->ah[i] = ibv_create_ah(ctx->pd,&(attr.ah_attr));

			if (!ctx->ah[i]) {
				fprintf(stderr, "Failed to create AH\n");
				return FAILURE;
			}
			user_param->ah_allocated = 1;
		}

		if (user_param->rate_limit_type == HW_RATE_LIMIT) {
			struct ibv_qp_attr qp_attr;
			struct ibv_qp_init_attr init_attr;
			int err, qp_static_rate = 0;

			memset(&qp_attr,0,sizeof(struct ibv_qp_attr));
			memset(&init_attr,0,sizeof(struct ibv_qp_init_attr));

			err = ibv_query_qp(ctx->qp[i], &qp_attr, IBV_QP_AV, &init_attr);
			if (err)
				fprintf(stderr, "ibv_query_qp failed to get ah_attr\n");
			else
				qp_static_rate = (int)(qp_attr.ah_attr.static_rate);

			//- Fall back to SW Limit only if flag undefined
			if(err ||
			   qp_static_rate != user_param->valid_hw_rate_limit_index ||
			   user_param->link_type != IBV_LINK_LAYER_INFINIBAND) {
				if(!user_param->is_rate_limit_type) {
					user_param->rate_limit_type = SW_RATE_LIMIT;
					fprintf(stderr, "\x1b[31mThe QP failed to accept HW rate limit, providing SW rate limit \x1b[0m\n");
				} else {
					fprintf(stderr, "\x1b[31mThe QP failed to accept HW rate limit  \x1b[0m\n");
					return FAILURE;
				}
			}
		}

		if((user_param->use_xrc || user_param->connection_type == DC) && (user_param->duplex || user_param->tst == LAT))
			xrc_offset = user_param->num_of_qps / 2;

	}
	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
void ctx_set_send_wqes(struct pingpong_context *ctx,
		struct perftest_parameters *user_param,
		struct pingpong_dest *rem_dest)
{
	if (validation_is_async(user_param->data_validation) && rem_dest != NULL) {
		if (user_param->verb == READ)
			ctx_set_send_wqes_data_val_read(ctx, user_param, rem_dest);
		else
			ctx_set_send_wqes_data_val_write(ctx, user_param, rem_dest);
	} else {
		ctx_set_send_reg_wqes(ctx,user_param,rem_dest);
	}
}

/* ctx_post_send_work_request_func_pointer.
 *
 * Description :
 *
 * Chooses the correct pointer to be used to call funtion for posting WR
 * using new posting API.
 *
 * Parameters :
 *
 *	ctx         - Test Context.
 *	user_param  - user_parameters struct for this test.
 *
 * Return Value : void.
 *
 */
#ifdef HAVE_IBV_WR_API
static void ctx_post_send_work_request_func_pointer(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	int use_inl = user_param->size <= user_param->inline_size;
	int use_enc = user_param->aes_xts;
	switch (user_param->connection_type) {
	case DC:
		switch (user_param->verb) {
			case SEND_IMM:
			case SEND:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_inl_dc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_sge_dc;
				}
				break;
			case WRITE_IMM:
			case WRITE:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_inl_dc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_sge_dc;
				}
				break;
			case READ:
				ctx->new_post_send_work_request_func_pointer = &new_post_read_sge_dc;
				break;
			case ATOMIC:
				if (user_param->atomicType == FETCH_AND_ADD) {
					ctx->new_post_send_work_request_func_pointer = &new_post_atomic_fa_sge_dc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_atomic_cs_sge_dc;
				}
				break;
			default:
				fprintf(stderr, "The post send properties are not supported on DC. \n");
		}
		break;
	case RC:
		switch (user_param->verb) {
			case SEND_IMM:
			case SEND:
				if (use_enc) {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_sge_enc_rc;
				}
				else if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_inl_rc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_sge_rc;
				}
				break;
			case WRITE_IMM:
			case WRITE:
				if(use_enc) {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_sge_enc_rc;
				}
				else if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_inl_rc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_sge_rc;
				}
				break;
			case READ:
				if(use_enc) {
					ctx->new_post_send_work_request_func_pointer = &new_post_read_sge_enc_rc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_read_sge_rc;
				}
				break;
			case ATOMIC:
				if (user_param->atomicType == FETCH_AND_ADD) {
					ctx->new_post_send_work_request_func_pointer = &new_post_atomic_fa_sge_rc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_atomic_cs_sge_rc;
				}
				break;
			default:
				fprintf(stderr, "The post send properties are not supported on RC. \n");
		}
		break;
	case UD:
		switch (user_param->verb) {
			case SEND_IMM:
			case SEND:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_inl_ud;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_sge_ud;
				}
				break;
			default:
				fprintf(stderr, "The post send properties are not supported on UD. \n");
		}
		break;
	case UC:
		switch (user_param->verb) {
			case SEND_IMM:
			case SEND:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_inl_uc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_sge_uc;
				}
				break;
			case WRITE_IMM:
			case WRITE:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_inl_uc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_sge_uc;
				}
				break;
			default:
				fprintf(stderr, "The post send properties are not supported on UD. \n");
		}
		break;
	case XRC:
		switch (user_param->verb) {
			case SEND_IMM:
			case SEND:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_inl_xrc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_sge_xrc;
				}
				break;
			case WRITE_IMM:
			case WRITE:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_inl_xrc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_sge_xrc;
				}
				break;
			case READ:
				ctx->new_post_send_work_request_func_pointer = &new_post_read_sge_xrc;
				break;
			case ATOMIC:
				if (user_param->atomicType == FETCH_AND_ADD) {
					ctx->new_post_send_work_request_func_pointer = &new_post_atomic_fa_sge_xrc;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_atomic_cs_sge_xrc;
				}
				break;
			default:
				fprintf(stderr, "The post send properties are not supported on RC. \n");
		}
		break;
	case SRD:
		switch (user_param->verb) {
			case SEND_IMM:
			case SEND:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_inl_srd;
				}
				else {
					ctx->new_post_send_work_request_func_pointer = &new_post_send_sge_srd;
				}
				break;
			case READ:
				ctx->new_post_send_work_request_func_pointer = &new_post_read_sge_srd;
				break;
			case WRITE_IMM:
			case WRITE:
				if (use_inl) {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_inl_srd;
				} else {
					ctx->new_post_send_work_request_func_pointer = &new_post_write_sge_srd;
				}
				break;
			default:
				fprintf(stderr, "The post send properties are not supported on SRD.\n");
		}
		break;
	default:
		fprintf(stderr, "Unsupported transport. \n");
	}
}
#endif

/******************************************************************************
 *
 ******************************************************************************/
void ctx_set_send_reg_wqes(struct pingpong_context *ctx,
		struct perftest_parameters *user_param,
		struct pingpong_dest *rem_dest)
{
	int i,j;
	int num_of_qps = user_param->num_of_qps;
	int xrc_offset = 0;
	uint32_t remote_qkey;

	if((user_param->use_xrc || user_param->connection_type == DC) && (user_param->duplex || user_param->tst == LAT)) {
		num_of_qps /= 2;
		xrc_offset = num_of_qps;
	}

	for (i = 0; i < num_of_qps ; i++) {
		if (user_param->connection_type == DC)
		{
			ctx->r_dctn[i] = rem_dest[xrc_offset + i].qpn;
		}
		memset(&ctx->wr[i*user_param->post_list],0,sizeof(struct ibv_send_wr));
		ctx->sge_list[i*user_param->post_list].addr = buf_to_mr_addr(ctx, i, ctx->buf[i]);

		if (user_param->mac_fwd) {
			if (user_param->mr_per_qp) {
				ctx->sge_list[i*user_param->post_list].addr =
					(uintptr_t)ctx->buf[0] + (num_of_qps + i)*BUFF_SIZE(ctx->size,ctx->cycle_buffer);
			} else {
				ctx->sge_list[i*user_param->post_list].addr = (uintptr_t)ctx->buf[i];
			}
		}

		if (user_param->verb == WRITE || user_param->verb == WRITE_IMM || user_param->verb == READ)
			ctx->wr[i*user_param->post_list].wr.rdma.remote_addr   = rem_dest[xrc_offset + i].vaddr;

		else if (user_param->verb == ATOMIC)
			ctx->wr[i*user_param->post_list].wr.atomic.remote_addr = rem_dest[xrc_offset + i].vaddr;

		if (user_param->tst == BW || user_param->tst == LAT_BY_BW) {

			ctx->scnt[i] = 0;
			ctx->ccnt[i] = 0;
			ctx->my_addr[i] = buf_to_mr_addr(ctx, i, ctx->buf[i]);
			if (user_param->verb != SEND && user_param->verb != SEND_IMM)
				ctx->rem_addr[i] = rem_dest[xrc_offset + i].vaddr;
		}

		for (j = 0; j < user_param->post_list; j++) {

			ctx->sge_list[i*user_param->post_list + j].length =
				(user_param->connection_type == RawEth) ? (user_param->size - HW_CRC_ADDITION) : user_param->size;

			ctx->sge_list[i*user_param->post_list + j].lkey = user_param->use_null_mr ? ctx->null_mr->lkey : ctx->mr[i]->lkey;

			if (j > 0) {

				ctx->sge_list[i*user_param->post_list +j].addr = ctx->sge_list[i*user_param->post_list + (j-1)].addr;

				if (((user_param->tst == BW || user_param->tst == LAT_BY_BW) && user_param->size <= (ctx->cycle_buffer / 2)) ||
						validation_is_sync(user_param->data_validation))
					increase_loc_addr(&ctx->sge_list[i*user_param->post_list +j],user_param->size,
							j-1,ctx->my_addr[i],0,ctx->cache_line_size,ctx->cycle_buffer);
			}

			ctx->wr[i*user_param->post_list + j].sg_list = &ctx->sge_list[i*user_param->post_list + j];
			ctx->wr[i*user_param->post_list + j].num_sge = MAX_SEND_SGE;
			ctx->wr[i*user_param->post_list + j].wr_id   = build_wr_id(i * user_param->post_list + j, i);

			/* In synchronous data validation the immediate field carries the address
			 * offset from the beginning of the QP buffer, so the receiver knows where
			 * to start validating from in the reference buffer.
			 */
			if (validation_is_sync(user_param->data_validation)) {
				ctx->wr[i*user_param->post_list + j].imm_data = ctx->sge_list[i*user_param->post_list +j].addr - (uintptr_t)ctx->buf[i];
			} else if (user_param->verb == SEND_IMM || user_param->verb == WRITE_IMM) {
				ctx->wr[i*user_param->post_list + j].imm_data = htobe32(DEF_IMM);
			}

			if (j == (user_param->post_list - 1)) {
				ctx->wr[i*user_param->post_list + j].next = NULL;
			} else {
				ctx->wr[i*user_param->post_list + j].next = &ctx->wr[i*user_param->post_list+j+1];
			}

			if ((j + 1) % user_param->cq_mod == 0) {
				ctx->wr[i*user_param->post_list + j].send_flags = IBV_SEND_SIGNALED;
			} else {
				ctx->wr[i*user_param->post_list + j].send_flags = 0;
			}

			if (user_param->verb == ATOMIC) {
				ctx->wr[i*user_param->post_list + j].opcode = opcode_atomic_array[user_param->atomicType];
			}
			else {
				ctx->wr[i*user_param->post_list + j].opcode = opcode_verbs_array[user_param->verb];
			}
			if (user_param->verb == WRITE || user_param->verb == WRITE_IMM || user_param->verb == READ) {

				ctx->wr[i*user_param->post_list + j].wr.rdma.rkey = rem_dest[xrc_offset + i].rkey;
				if (user_param->connection_type == SRD)
					ctx->rem_qpn[xrc_offset + i] = rem_dest[xrc_offset + i].qpn;
				if (j > 0) {

					ctx->wr[i*user_param->post_list + j].wr.rdma.remote_addr =
						ctx->wr[i*user_param->post_list + (j-1)].wr.rdma.remote_addr;

					if (((user_param->tst == BW || user_param->tst == LAT_BY_BW ) && user_param->size <= (ctx->cycle_buffer / 2)) ||
							validation_is_sync(user_param->data_validation))
						increase_rem_addr(&ctx->wr[i*user_param->post_list + j],user_param->size,
								j-1,ctx->rem_addr[i],WRITE,ctx->cache_line_size,ctx->cycle_buffer);
				}

			} else if (user_param->verb == ATOMIC) {

				ctx->wr[i*user_param->post_list + j].wr.atomic.rkey = rem_dest[xrc_offset + i].rkey;

				if (j > 0) {

					ctx->wr[i*user_param->post_list + j].wr.atomic.remote_addr =
						ctx->wr[i*user_param->post_list + j-1].wr.atomic.remote_addr;
					if (user_param->tst == BW || user_param->tst == LAT_BY_BW)
						increase_rem_addr(&ctx->wr[i*user_param->post_list + j],user_param->size,
								j-1,ctx->rem_addr[i],ATOMIC,ctx->cache_line_size,ctx->cycle_buffer);
				}

				if (user_param->atomicType == FETCH_AND_ADD)
					ctx->wr[i*user_param->post_list + j].wr.atomic.compare_add = ATOMIC_ADD_VALUE;

				else
					ctx->wr[i*user_param->post_list + j].wr.atomic.swap = ATOMIC_SWAP_VALUE;


			} else if (user_param->verb == SEND || user_param->verb == SEND_IMM) {

				if (user_param->connection_type == UD || user_param->connection_type == SRD) {

					ctx->wr[i*user_param->post_list + j].wr.ud.ah = ctx->ah[i];
					if (user_param->work_rdma_cm) {
						ctx->rem_qpn[xrc_offset + i] = ctx->cma_master.nodes[i].remote_qpn;
						remote_qkey = ctx->cma_master.nodes[i].remote_qkey;
					} else {
						ctx->rem_qpn[xrc_offset + i] = rem_dest[xrc_offset + i].qpn;
						remote_qkey = DEF_QKEY;
					}
					ctx->wr[i*user_param->post_list + j].wr.ud.remote_qkey = remote_qkey;
					ctx->wr[i*user_param->post_list + j].wr.ud.remote_qpn = ctx->rem_qpn[xrc_offset + i];
				}
			}

			if ((user_param->verb == SEND || user_param->verb == SEND_IMM || user_param->verb == WRITE || user_param->verb == WRITE_IMM)
			    && user_param->size <= user_param->inline_size)
				ctx->wr[i*user_param->post_list + j].send_flags |= IBV_SEND_INLINE;

			#ifdef HAVE_XRCD
			if (user_param->use_xrc)
				ctx->wr[i*user_param->post_list + j].qp_type.xrc.remote_srqn = rem_dest[xrc_offset + i].srqn;
			#endif
		}
	}
}

/* Setup WRs for WRITE data validation (data WR + atomic WR per QP) */
void ctx_set_send_wqes_data_val_write(struct pingpong_context *ctx,
	struct perftest_parameters *user_param,
	struct pingpong_dest *rem_dest)
{
	int i;
	int num_of_qps = user_param->num_of_qps;

	for (i = 0; i < 3; i++) {
		ctx->sge_list[i].addr = buf_to_mr_addr(ctx, 0, ctx->buf[0]) + i*ctx->payload_size;
		ctx->sge_list[i].length = ctx->payload_size;
		ctx->sge_list[i].lkey = ctx->mr[0]->lkey;
	}

	/* Atomic returns go to a dedicated trash area (not recv_slots) */
	for (i = 0; i < num_of_qps; i++) {
		ctx->atomic_sge_list[i].addr = buf_to_mr_addr(ctx, 0, ctx->buf[0]) + ctx->atomic_returns_offset + i * sizeof(uint64_t);
		ctx->atomic_sge_list[i].length = 8;
		ctx->atomic_sge_list[i].lkey = ctx->mr[0]->lkey;
	}

	uint64_t remote_tail_markers_address = rem_dest[0].tail_markers_vaddr;
	memset(ctx->wr, 0, sizeof(struct ibv_send_wr) * 2*num_of_qps);
	for (i = 0; i < num_of_qps ; i++) {
		ctx->wr[i].wr.rdma.remote_addr  = rem_dest[i].vaddr;
		ctx->wr[i+num_of_qps].wr.rdma.remote_addr = remote_tail_markers_address;
		ctx->wr[i+num_of_qps].wr.atomic.remote_addr = remote_tail_markers_address;
		ctx->scnt[i] = 0;
		ctx->ccnt[i] = 0;
		ctx->my_addr[i] = buf_to_mr_addr(ctx, i, ctx->buf[i]);
		ctx->rem_addr[i] = rem_dest[i].vaddr;

		ctx->wr[i].sg_list = &ctx->sge_list[0];
		ctx->wr[i].num_sge = MAX_SEND_SGE;
		ctx->wr[i].wr_id   = build_wr_id(i, i);
		ctx->wr[i].send_flags = IBV_SEND_SIGNALED;
		ctx->wr[i].next = NULL;
		ctx->wr[i].opcode = opcode_verbs_array[user_param->verb];
		ctx->wr[i].wr.rdma.rkey = rem_dest[i].rkey;

		ctx->wr[i+num_of_qps].sg_list = &ctx->atomic_sge_list[i];
		ctx->wr[i+num_of_qps].num_sge = MAX_SEND_SGE;
		ctx->wr[i+num_of_qps].wr_id   = build_wr_id(i+1000, i);
		ctx->wr[i+num_of_qps].send_flags &= ~IBV_SEND_SIGNALED;
		ctx->wr[i+num_of_qps].next = NULL;
		ctx->wr[i+num_of_qps].opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
		ctx->wr[i+num_of_qps].wr.rdma.rkey = rem_dest[i].rkey;
		ctx->wr[i+num_of_qps].wr.atomic.rkey = rem_dest[i].rkey;
		ctx->wr[i+num_of_qps].wr.atomic.compare_add = 1;
	}
}

/* Setup WRs for READ data validation (data WR + atomic WR per QP) */
void ctx_set_send_wqes_data_val_read(struct pingpong_context *ctx,
	struct perftest_parameters *user_param,
	struct pingpong_dest *rem_dest)
{
	int i, qp, slot;
	int num_of_qps = user_param->num_of_qps;
	uint32_t slots_per_qp = user_param->validation_chunk_size * user_param->validation_chunks_per_qp;
	uint64_t per_qp_recv_size = slots_per_qp * ctx->payload_size;
	uint64_t recv_slots_base = buf_to_mr_addr(ctx, 0, ctx->buf[0]) + ctx->recv_slots_offset;
	uint64_t atomic_returns_base = buf_to_mr_addr(ctx, 0, ctx->buf[0]) + ctx->atomic_returns_offset;

	for (qp = 0; qp < num_of_qps; qp++) {
		uint64_t qp_recv_base = recv_slots_base + qp * per_qp_recv_size;
		for (slot = 0; slot < (int)slots_per_qp; slot++) {
			int idx = qp * slots_per_qp + slot;
			ctx->sge_list[idx].addr = qp_recv_base + slot * ctx->payload_size;
			ctx->sge_list[idx].length = ctx->payload_size;
			ctx->sge_list[idx].lkey = ctx->mr[0]->lkey;
		}
	}

	for (qp = 0; qp < num_of_qps; qp++) {
		for (i = 0; i < user_param->validation_chunks_per_qp; i++) {
			int idx = qp * user_param->validation_chunks_per_qp + i;
			ctx->atomic_sge_list[idx].addr = atomic_returns_base + idx * sizeof(uint64_t);
			ctx->atomic_sge_list[idx].length = 8;
			ctx->atomic_sge_list[idx].lkey = ctx->mr[0]->lkey;
		}
	}

	uint64_t remote_tail_markers_base = rem_dest[0].tail_markers_vaddr;
	memset(ctx->wr, 0, sizeof(struct ibv_send_wr) * 2 * num_of_qps);

	for (i = 0; i < num_of_qps; i++) {
		ctx->scnt[i] = 0;
		ctx->ccnt[i] = 0;
		ctx->my_addr[i] = buf_to_mr_addr(ctx, i, ctx->buf[i]);
		ctx->rem_addr[i] = rem_dest[i].vaddr;

		ctx->wr[i].opcode = IBV_WR_RDMA_READ;
		ctx->wr[i].sg_list = &ctx->sge_list[i * slots_per_qp];
		ctx->wr[i].num_sge = 1;
		ctx->wr[i].wr_id = build_wr_id(i, i);
		ctx->wr[i].send_flags = IBV_SEND_SIGNALED;
		ctx->wr[i].next = NULL;
		ctx->wr[i].wr.rdma.remote_addr = rem_dest[i].vaddr;
		ctx->wr[i].wr.rdma.rkey = rem_dest[i].rkey;

		ctx->wr[i + num_of_qps].opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
		ctx->wr[i + num_of_qps].sg_list = &ctx->atomic_sge_list[i * user_param->validation_chunks_per_qp];
		ctx->wr[i + num_of_qps].num_sge = 1;
		ctx->wr[i + num_of_qps].wr_id = build_wr_id(i + 1000, i);
		ctx->wr[i + num_of_qps].send_flags = 0;
		ctx->wr[i + num_of_qps].next = NULL;
		ctx->wr[i + num_of_qps].wr.atomic.remote_addr = remote_tail_markers_base;
		ctx->wr[i + num_of_qps].wr.atomic.rkey = rem_dest[i].rkey;
		ctx->wr[i + num_of_qps].wr.atomic.compare_add = 1;
	}
}

static uint64_t set_recv_length(struct pingpong_context *ctx,
				struct perftest_parameters *user_param)
{
	enum ctx_device current_dev = ib_dev_name(ctx->context);
	int mtu = MTU_SIZE(user_param->curr_mtu);
	uint64_t length = SIZE(user_param->connection_type, user_param->size, 1);

	if (current_dev != HNS && user_param->use_srq == ON)
		length = ((length + mtu - 1 )/ mtu) * mtu;

	return length;
}

/******************************************************************************
 *
 ******************************************************************************/
int ctx_set_recv_wqes(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	int			i = 0,j,k;
	int			num_of_qps = user_param->num_of_qps;
	struct ibv_recv_wr	*bad_wr_recv;
	int			recv_depth = ctx->active_recv_qps ?
					     ctx->rposted : user_param->rx_depth;
	int			size_per_qp = recv_depth / user_param->recv_post_list;
	uint64_t length = set_recv_length(ctx, user_param);

	/* Write w/imm completions have zero recieve buffer length */
	if (user_param->verb == WRITE_IMM)
		length = 0;

	if((user_param->use_xrc || user_param->connection_type == DC) &&
				(user_param->duplex || user_param->tst == LAT)) {

		i = user_param->num_of_qps / 2;
		num_of_qps /= 2;
	}

	if (user_param->use_srq)
		size_per_qp /= user_param->num_of_qps;
	ctx->rposted = size_per_qp * user_param->recv_post_list;

	for (k = 0; i < user_param->num_of_qps; i++,k++) {
		if (!user_param->mr_per_qp) {
			ctx->recv_sge_list[i * user_param->recv_post_list].addr = buf_to_mr_addr(ctx, 0, ctx->buf[0]) +
				(num_of_qps + k) * ctx->send_qp_buff_size;
		} else {
			ctx->recv_sge_list[i * user_param->recv_post_list].addr = buf_to_mr_addr(ctx, i, ctx->buf[i]);
		}

		if (user_param->connection_type == UD)
			ctx->recv_sge_list[i * user_param->recv_post_list].addr += (ctx->cache_line_size - UD_ADDITION);

		ctx->rx_buffer_addr[i] = ctx->recv_sge_list[i * user_param->recv_post_list].addr;

		for (j = 0; j < user_param->recv_post_list; j++) {
			ctx->recv_sge_list[i * user_param->recv_post_list + j].length = length;
			ctx->recv_sge_list[i * user_param->recv_post_list + j].lkey   = user_param->use_null_mr ? ctx->null_mr->lkey : ctx->mr[i]->lkey;

			if (j > 0) {
				ctx->recv_sge_list[i * user_param->recv_post_list + j].addr = ctx->recv_sge_list[i * user_param->recv_post_list + j - 1].addr;

				if (((user_param->tst == BW || user_param->tst == LAT_BY_BW) && user_param->size <= (ctx->cycle_buffer / 2)) ||
						validation_is_sync(user_param->data_validation)) {
					increase_loc_addr(&ctx->recv_sge_list[i * user_param->recv_post_list + j],
							validation_is_sync(user_param->data_validation) ?
								SIZE(user_param->connection_type, user_param->size, 1) :
								user_param->size,
							j-1,
							ctx->rx_buffer_addr[i],
							user_param->connection_type,ctx->cache_line_size,ctx->cycle_buffer);
				}
			}

#ifdef HAVE_NUM_SGE_ZERO
// Setting num_sge=0 is supported by the vendor and using it for WRITE_IMM verb.
			if (user_param->verb == WRITE_IMM) {
				ctx->rwr[i * user_param->recv_post_list + j].sg_list = NULL;
				ctx->rwr[i * user_param->recv_post_list + j].num_sge = 0;
			}
			else 
#endif
			{
				ctx->rwr[i * user_param->recv_post_list + j].sg_list = &ctx->recv_sge_list[i * user_param->recv_post_list + j];
				ctx->rwr[i * user_param->recv_post_list + j].num_sge = MAX_RECV_SGE;
			}
			ctx->rwr[i * user_param->recv_post_list + j].wr_id   = build_wr_id(i * user_param->recv_post_list + j, i);

			if (j == (user_param->recv_post_list - 1))
				ctx->rwr[i * user_param->recv_post_list + j].next = NULL;
			else
				ctx->rwr[i * user_param->recv_post_list + j].next = &ctx->rwr[i * user_param->recv_post_list + j + 1];
		}

		if (ctx->active_recv_qps && i >= ctx->active_recv_qps)
			continue;

		for (j = 0; j < size_per_qp ; ++j) {

			if (user_param->use_srq) {

				if (ibv_post_srq_recv(ctx->srq,&ctx->rwr[i * user_param->recv_post_list], &bad_wr_recv)) {
					fprintf(stderr, "Couldn't post recv SRQ = %d: counter=%d\n",i,j);
					return 1;
				}

			} else {

				if (ibv_post_recv(ctx->qp[i],&ctx->rwr[i * user_param->recv_post_list],&bad_wr_recv)) {
					fprintf(stderr, "Couldn't post recv Qp = %d: counter=%d\n",i,j);
					return 1;
				}
			}

			if (user_param->recv_post_list == 1 && (user_param->tst == BW || user_param->tst == LAT_BY_BW) &&
					user_param->size <= (ctx->cycle_buffer / 2)) {
				increase_loc_addr(&ctx->recv_sge_list[i * user_param->recv_post_list],
						user_param->size,
						j,
						ctx->rx_buffer_addr[i],
						user_param->connection_type,ctx->cache_line_size,ctx->cycle_buffer);
			}
		}
		ctx->recv_sge_list[i * user_param->recv_post_list].addr = ctx->rx_buffer_addr[i];
	}
	return 0;
}

int ctx_alloc_credit(struct pingpong_context *ctx,
		struct perftest_parameters *user_param,
		struct pingpong_dest *my_dest)
{
	int buf_size = 2*user_param->num_of_qps*sizeof(uint32_t);
	int flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE;
	int i;

	ALLOCATE(ctx->ctrl_buf,uint32_t,2*user_param->num_of_qps);
	memset(&ctx->ctrl_buf[0],0,buf_size);

	ctx->credit_buf = (uint32_t *)ctx->ctrl_buf + user_param->num_of_qps;
	ctx->credit_cnt = user_param->rx_depth/3;

	ctx->credit_mr = ibv_reg_mr(ctx->pd,ctx->ctrl_buf,buf_size,flags);
	if (!ctx->credit_mr) {
		fprintf(stderr, "Couldn't allocate MR\n");
		free(ctx->ctrl_buf);
		return FAILURE;
	}
	for (i = 0; i < user_param->num_of_qps; i++) {
		my_dest[i].rkey  = ctx->credit_mr->rkey;
		my_dest[i].vaddr = (uintptr_t)ctx->credit_buf + i*sizeof(uint32_t);
	}
	return 0;
}

/* Should be called after the remote keys have been exchanged */
int ctx_set_credit_wqes(struct pingpong_context *ctx,
		struct perftest_parameters *user_param,
		struct pingpong_dest *rem_dest)
{
	int i;
	ALLOCATE(ctx->ctrl_wr,struct ibv_send_wr,user_param->num_of_qps);
	ALLOCATE(ctx->ctrl_sge_list,struct ibv_sge,user_param->num_of_qps);

	for (i = 0; i < user_param->num_of_qps; i++) {
		memset(&ctx->ctrl_wr[i],0,sizeof(struct ibv_send_wr));

		ctx->ctrl_sge_list[i].addr = (uintptr_t)ctx->ctrl_buf + (i*sizeof(uint32_t));
		ctx->ctrl_sge_list[i].length = sizeof(uint32_t);
		ctx->ctrl_sge_list[i].lkey = ctx->credit_mr->lkey;

		ctx->ctrl_wr[i].opcode = IBV_WR_RDMA_WRITE;
		ctx->ctrl_wr[i].sg_list = &ctx->ctrl_sge_list[i];
		ctx->ctrl_wr[i].num_sge = 1;
		ctx->ctrl_wr[i].wr_id = build_wr_id(i, i);
		ctx->ctrl_wr[i].send_flags = IBV_SEND_SIGNALED;
		ctx->ctrl_wr[i].next = NULL;

		ctx->ctrl_wr[i].wr.rdma.remote_addr = rem_dest[i].vaddr;
		ctx->ctrl_wr[i].wr.rdma.rkey = rem_dest[i].rkey;
	}
	return 0;
}

static int clean_scq_credit(int send_cnt,struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	int 		i = 0, sne;
	struct ibv_wc 	*swc = NULL;
	int		return_value = 0;
	if (!send_cnt)
		return 0;

	ALLOCATE(swc,struct ibv_wc,user_param->tx_depth);
	do {
		sne = ibv_poll_cq(ctx->send_cq,user_param->tx_depth,swc);
		if (sne > 0) {
			for (i = 0; i < sne; i++) {
				if (swc[i].status != IBV_WC_SUCCESS) {
					fprintf(stderr, "Poll send CQ error status=%u qp %d\n",
							swc[i].status,(int)swc[i].qp_num);
					return_value = FAILURE;
					goto cleaning;
				}
				send_cnt--;
			}

		} else if (sne < 0) {
			fprintf(stderr, "Poll send CQ to clean credit failed ne=%d\n",sne);
			return_value = FAILURE;
			goto cleaning;
		}
	} while(send_cnt > 0);

cleaning:
	free(swc);
	return return_value;
}

/******************************************************************************
 *
 ******************************************************************************/
int perform_warm_up(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	int 			ne,qp_index,warmindex,warmupsession;
	int			warmup_cqe_credit;
	int 			err = 0;
	struct ibv_wc 		wc;
	struct ibv_wc 		*wc_for_cleaning = NULL;
	int 			num_of_qps = user_param->num_of_qps;
	int			return_value = 0;
	int			set_signaled = 0;

	if(user_param->duplex && (user_param->use_xrc || user_param->connection_type == DC))
		num_of_qps /= 2;

	warmupsession = (user_param->post_list == 1) ? user_param->tx_depth : user_param->post_list;
	warmup_cqe_credit = user_param->post_list == 1 ?
			    1 : user_param->cq_mod;
	ALLOCATE(wc_for_cleaning,struct ibv_wc,user_param->tx_depth);

#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
#endif

	/* Clean up the pipe */
	ne = ibv_poll_cq(ctx->send_cq,user_param->tx_depth,wc_for_cleaning);

	for (qp_index=0 ; qp_index < num_of_qps ; qp_index++) {
		/* ask for completion on this wr */
		if (user_param->post_list == 1 && !(ctx->wr[qp_index].send_flags & IBV_SEND_SIGNALED)) {
			ctx->wr[qp_index].send_flags |= IBV_SEND_SIGNALED;
			set_signaled = 1;
		}

		for (warmindex = 0 ;warmindex < warmupsession ;warmindex += user_param->post_list) {
			err = post_send_method(ctx, qp_index, user_param);
			if (err) {
				fprintf(stderr,"Couldn't post send during warm up: qp index %d scnt=%d \n",qp_index,warmindex);
				return_value = FAILURE;
				goto cleaning;
			}
		}

		/* Clear the flag to avoid affecting subsequent tests. */
		if (set_signaled) {
			ctx->wr[qp_index].send_flags &= ~IBV_SEND_SIGNALED;
			set_signaled = 0;
		}

		do {

			ne = ibv_poll_cq(ctx->send_cq,1,&wc);
			if (ne > 0) {

				//coverity[uninit_use]
				if (wc.status != IBV_WC_SUCCESS) {
					return_value = FAILURE;
					goto cleaning;
				}

				warmindex -= warmup_cqe_credit;

			} else if (ne < 0) {
				return_value = FAILURE;
				goto cleaning;
			}

		} while (warmindex);
	}

cleaning:
	free(wc_for_cleaning);
	return return_value;
}

enum duration_epoch_phase {
	EPOCH_WARMUP,
	EPOCH_WARMUP_CLOSE,
	EPOCH_WARMUP_DRAIN,
	EPOCH_SAMPLE,
	EPOCH_SAMPLE_CLOSE,
	EPOCH_SAMPLE_DRAIN,
	EPOCH_COOLDOWN,
	EPOCH_DONE,
};

static int set_duration_deadline(struct timespec *deadline, int seconds)
{
	if (clock_gettime(CLOCK_MONOTONIC, deadline))
		return FAILURE;

	deadline->tv_sec += seconds;
	return SUCCESS;
}

static int check_deadline(const struct timespec *deadline)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now))
		return -1;

	if (now.tv_sec != deadline->tv_sec)
		return now.tv_sec > deadline->tv_sec;

	return now.tv_nsec >= deadline->tv_nsec;
}

static int check_cq_mod_alignment(struct pingpong_context *ctx,
				  int num_of_qps, int cq_mod)
{
	int index;

	for (index = 0; index < num_of_qps; index++) {
		if (ctx->scnt[index] % cq_mod)
			return 0;
	}

	return 1;
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_bw(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t           	totscnt = 0;
	uint64_t       	   	totccnt = 0;
	int                	i = 0;
	int			index;
	int			ne = 0;
	uint64_t	   	tot_iters;
	int			err = 0;
	struct ibv_wc 	   	*wc = NULL;
	int 			num_of_qps = user_param->num_of_qps;
	/* Rate Limiter*/
	int 			rate_limit_pps = 0;
	double 			gap_time = 0;	/* in usec */
	cycles_t 		gap_cycles = 0;	/* in cycles */
	cycles_t 		gap_deadline = 0;
	double 		number_of_bursts = 0;
	int 			burst_iter = 0;
	int 			is_sending_burst = 0;
	int 			cpu_mhz = 0;
	int 			return_value = 0;
	int			qp_index;
	int			send_flows_index = 0;
	int			address_offset = 0;
	int			flows_burst_iter = 0;
	int			duration_epoch;
	int			deadline_status;
	int			sample_duration;
	uint64_t		sample_start_scnt = 0;
	uint64_t		sample_end_scnt = 0;
	struct timespec		duration_deadline;
	enum duration_epoch_phase duration_phase = EPOCH_DONE;

	if (qp_hist_init_context(ctx, user_param))
		return FAILURE;

	struct dyn_poll_ctx *dyn_ctx = init_dyn_poll_ctx(user_param);
	if (!dyn_ctx) {
		fprintf(stderr, "Failed to allocate dynamic polling context\n");
		return FAILURE;
	}

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	ALLOCATE(wc ,struct ibv_wc ,dyn_ctx->config.max);
	/*
	 * A moderated CQE credits multiple WRs. Use drained, CQ-aligned
	 * boundaries so one CQE cannot straddle two duration phases.
	 */
	duration_epoch = user_param->test_type == DURATION &&
			 user_param->verb == READ && user_param->cq_mod > 1;
	sample_duration = user_param->duration - 2 * user_param->margin;

	if (duration_epoch) {
		user_param->iters = 0;
		user_param->state = START_STATE;
		if (user_param->margin > 0) {
			duration_phase = EPOCH_WARMUP;
			if (set_duration_deadline(&duration_deadline,
						  user_param->margin)) {
				perror("clock_gettime");
				return_value = FAILURE;
				goto cleaning;
			}
		} else {
			duration_phase = EPOCH_SAMPLE;
			user_param->state = SAMPLE_STATE;
			get_cpu_stats(user_param, 1);
			user_param->tposted[0] = get_cycles();
			if (set_duration_deadline(&duration_deadline,
						  sample_duration)) {
				perror("clock_gettime");
				return_value = FAILURE;
				goto cleaning;
			}
		}
	} else if (user_param->test_type == DURATION) {
		duration_param=user_param;
		duration_param->state = START_STATE;
		signal(SIGALRM, catch_alarm);
		if (user_param->margin > 0 )
			alarm(user_param->margin);
		else
			catch_alarm(0); /* move to next state */

		user_param->iters = 0;
	}

	if (user_param->duplex && (user_param->use_xrc || user_param->connection_type == DC))
		num_of_qps /= 2;

	/* Will be 0, in case of Duration (look at force_dependencies or in the exp above). */
	tot_iters = (uint64_t)user_param->iters*num_of_qps;

	if (!duration_epoch && user_param->test_type == DURATION &&
	    user_param->state != START_STATE && user_param->margin > 0) {
		fprintf(stderr, "Failed: margin is not long enough (taking samples before warmup ends)\n");
		fprintf(stderr, "Please increase margin or decrease tx_depth\n");
		return_value = FAILURE;
		goto cleaning;
	}

	if (user_param->test_type == ITERATIONS && user_param->noPeak == ON)
		user_param->tposted[0] = get_cycles();

	/* If using rate limiter, calculate gap time between bursts */
	if (user_param->rate_limit_type == SW_RATE_LIMIT ) {
		/* Calculate rate limit in pps */
		switch (user_param->rate_units) {
			case MEGA_BYTE_PS:
				rate_limit_pps = ((double)(user_param->rate_limit) / user_param->size) * 1048576;
				break;
			case GIGA_BIT_PS:
				rate_limit_pps = ((double)(user_param->rate_limit) / (user_param->size * 8)) * 1000000000;
				break;
			case PACKET_PS:
				rate_limit_pps = user_param->rate_limit;
				break;
			default:
				fprintf(stderr, " Failed: Unknown rate limit units\n");
				return_value = FAILURE;
				goto cleaning;
		}
		cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
		if (cpu_mhz <= 0) {
			fprintf(stderr, "Failed: couldn't acquire cpu frequency for rate limiter.\n");
		}
		number_of_bursts = (double)rate_limit_pps / (double)user_param->burst_size;
		gap_time = 1000000 * (1.0 / number_of_bursts);
		gap_cycles = cpu_mhz * gap_time;
	}

	gap_deadline = get_cycles();

	/* main loop for posting */
	while (totscnt < tot_iters  || totccnt < tot_iters ||
		(user_param->test_type == DURATION && user_param->state != END_STATE) ) {

		qp_hist_sync_duration(ctx, user_param);
		if (duration_epoch) {
			if (duration_phase == EPOCH_COOLDOWN) {
				deadline_status =
					check_deadline(&duration_deadline);
				if (deadline_status < 0) {
					perror("clock_gettime");
					return_value = FAILURE;
					goto cleaning;
				}
				if (deadline_status) {
					user_param->state = END_STATE;
					break;
				}
			} else if (duration_phase == EPOCH_WARMUP ||
				   duration_phase == EPOCH_SAMPLE) {
				deadline_status =
					check_deadline(&duration_deadline);
				if (deadline_status < 0) {
					perror("clock_gettime");
					return_value = FAILURE;
					goto cleaning;
				}
				if (deadline_status) {
					duration_phase =
						duration_phase ==
						EPOCH_WARMUP ?
						EPOCH_WARMUP_CLOSE :
						EPOCH_SAMPLE_CLOSE;
				}
			}

			if (duration_phase == EPOCH_WARMUP_CLOSE &&
			    check_cq_mod_alignment(ctx, num_of_qps,
						   user_param->cq_mod))
				duration_phase = EPOCH_WARMUP_DRAIN;

			if (duration_phase == EPOCH_SAMPLE_CLOSE &&
			    check_cq_mod_alignment(ctx, num_of_qps,
						   user_param->cq_mod)) {
				sample_end_scnt = totscnt;
				duration_phase = EPOCH_SAMPLE_DRAIN;
			}

			if (duration_phase == EPOCH_WARMUP_DRAIN &&
			    totccnt == totscnt) {
				sample_start_scnt = totscnt;
				user_param->iters_per_port[0] = 0;
				user_param->iters_per_port[1] = 0;
				user_param->state = SAMPLE_STATE;
				qp_hist_sync_duration(ctx, user_param);
				get_cpu_stats(user_param, 1);
				user_param->tposted[0] = get_cycles();
				if (set_duration_deadline(&duration_deadline,
							  sample_duration)) {
					perror("clock_gettime");
					return_value = FAILURE;
					goto cleaning;
				}
				duration_phase = EPOCH_SAMPLE;
			}

			if (duration_phase == EPOCH_SAMPLE_DRAIN &&
			    totccnt == sample_end_scnt) {
				user_param->iters =
					sample_end_scnt - sample_start_scnt;
				user_param->tcompleted[0] = get_cycles();
				get_cpu_stats(user_param, 2);
				user_param->state = STOP_SAMPLE_STATE;
				qp_hist_sync_duration(ctx, user_param);
				if (!user_param->margin) {
					user_param->state = END_STATE;
					break;
				}
				if (set_duration_deadline(&duration_deadline,
							  user_param->margin)) {
					perror("clock_gettime");
					return_value = FAILURE;
					goto cleaning;
				}
				duration_phase = EPOCH_COOLDOWN;
			}
		}
		/* main loop to run over all the qps and post each time n messages */
		for (index =0 ; index < num_of_qps ; index++) {
			if (user_param->rate_limit_type == SW_RATE_LIMIT && is_sending_burst == 0) {
				if (gap_deadline > get_cycles()) {
					/* Go right to cq polling until gap time is over. */
					continue;
				}
				gap_deadline = gap_deadline + gap_cycles;
				is_sending_burst = 1;
				burst_iter = 0;
			}
			while ((ctx->scnt[index] < user_param->iters || user_param->test_type == DURATION) &&
					(ctx->scnt[index] + user_param->post_list) <= (user_param->tx_depth + ctx->ccnt[index]) &&
					!((user_param->rate_limit_type == SW_RATE_LIMIT ) && is_sending_burst == 0)) {
				if (duration_epoch &&
				    (duration_phase == EPOCH_WARMUP ||
				     duration_phase == EPOCH_SAMPLE)) {
					deadline_status = check_deadline(
						&duration_deadline);
					if (deadline_status < 0) {
						perror("clock_gettime");
						return_value = FAILURE;
						goto cleaning;
					}
					if (deadline_status) {
						duration_phase =
							duration_phase ==
							EPOCH_WARMUP ?
							EPOCH_WARMUP_CLOSE :
							EPOCH_SAMPLE_CLOSE;
					}
				}

				if (duration_epoch &&
				    ((duration_phase ==
				      EPOCH_WARMUP_CLOSE ||
				      duration_phase ==
				      EPOCH_SAMPLE_CLOSE) &&
				     !(ctx->scnt[index] % user_param->cq_mod)))
					break;

				if (duration_epoch &&
				    (duration_phase ==
				     EPOCH_WARMUP_DRAIN ||
				     duration_phase ==
				     EPOCH_SAMPLE_DRAIN))
					break;

				if (ctx->send_rcredit) {
					uint32_t swindow = ctx->scnt[index] + user_param->post_list - ctx->credit_buf[index];
					if (swindow >= user_param->rx_depth)
						break;
				}
				if (user_param->post_list == 1 && (ctx->scnt[index] % user_param->cq_mod == 0 && user_param->cq_mod > 1)
					&& !(ctx->scnt[index] == (user_param->iters - 1) && user_param->test_type == ITERATIONS)) {

					ctx->wr[index].send_flags &= ~IBV_SEND_SIGNALED;
				}

				if (user_param->noPeak == OFF)
					user_param->tposted[totscnt] = get_cycles();

				if (user_param->test_type == DURATION && user_param->state == END_STATE)
					break;

			err = post_send_method(ctx, index, user_param);
			if (err) {
				fprintf(stderr,"Couldn't post send: qp %d scnt=%lu || err=%d tx_depth=%d\n",index,ctx->scnt[index],err,user_param->tx_depth	);
				return_value = FAILURE;
				goto cleaning;
			}

			/* if we have more than single flow and the burst iter is the last one */
			if (user_param->flows != DEF_FLOWS) {
				if (++flows_burst_iter == user_param->flows_burst) {
					flows_burst_iter = 0;
					/* inc the send_flows_index and update the address */
					if (++send_flows_index == user_param->flows)
						send_flows_index = 0;
					address_offset = send_flows_index * ctx->flow_buff_size;
					ctx->sge_list[index * user_param->post_list].addr =
						ctx->my_addr[index] + address_offset;
				}
			}

			if (user_param->post_list == 1 && user_param->size <= (ctx->cycle_buffer / 2)) {
					increase_loc_addr(ctx->wr[index].sg_list,user_param->size, ctx->scnt[index],
							ctx->my_addr[index] + address_offset , 0, ctx->cache_line_size,
							ctx->cycle_buffer);

				if (user_param->verb != SEND && user_param->verb != SEND_IMM) {
					increase_rem_addr(&ctx->wr[index], user_param->size,
							ctx->scnt[index], ctx->rem_addr[index], user_param->verb,
							ctx->cache_line_size, ctx->cycle_buffer);
				}
			}

			ctx->scnt[index] += user_param->post_list;
			totscnt += user_param->post_list;
			if (duration_epoch && user_param->report_per_port &&
			    (duration_phase == EPOCH_SAMPLE ||
			     duration_phase == EPOCH_SAMPLE_CLOSE)) {
				user_param->iters_per_port[
					user_param->port_by_qp[index]] +=
					user_param->post_list;
			}

				/* ask for completion on this wr */
				if (user_param->post_list == 1 &&
						(ctx->scnt[index]%user_param->cq_mod == user_param->cq_mod - 1 ||
							(user_param->test_type == ITERATIONS && ctx->scnt[index] == user_param->iters - 1))) {
						ctx->wr[index].send_flags |= IBV_SEND_SIGNALED;
				}

				/* Check if a full burst was sent. */
				if (user_param->rate_limit_type == SW_RATE_LIMIT) {
					burst_iter += user_param->post_list;
					if (burst_iter >= user_param->burst_size) {
						is_sending_burst = 0;
					}
				}
			}
		}

		if (totccnt < tot_iters || (user_param->test_type == DURATION &&  totccnt < totscnt)) {
				/* Make sure all completions from previous event were polled before waiting for another */
				if (user_param->use_event && ne == 0) {
					if (ctx_notify_events(ctx->send_channel)) {
						fprintf(stderr, "Couldn't request CQ notification\n");
						return_value = FAILURE;
						goto cleaning;
					}
				}

				/* Dynamic CQE poll size adaptation */
				ne = poll_completions(
					ctx->send_cq,
					wc,
					dyn_ctx,
					totccnt,
					&user_param->dynamic_cqe_poll);

				if (ne > 0) {
					for (i = 0; i < ne; i++) {
						qp_index = (int)get_wr_id_qp_index(wc[i].wr_id);

						if (wc[i].status != IBV_WC_SUCCESS) {
							NOTIFY_COMP_ERROR_SEND(wc[i],totscnt,totccnt);
							return_value = FAILURE;
							goto cleaning;
						}
						int fill = user_param->cq_mod;
						if (user_param->fill_count && ctx->ccnt[qp_index] + user_param->cq_mod > user_param->iters) {
							fill = user_param->iters - ctx->ccnt[qp_index];
						}
						ctx->ccnt[qp_index] += fill;
						totccnt += fill;

						if (user_param->noPeak == OFF) {
							if (totccnt > tot_iters)
								user_param->tcompleted[user_param->iters*num_of_qps - 1] = get_cycles();
							else
								user_param->tcompleted[totccnt-1] = get_cycles();
						}

						record_tx(ctx, user_param,
							  qp_index, fill);

						if (!duration_epoch &&
						    user_param->test_type ==
							DURATION &&
						    user_param->state ==
							SAMPLE_STATE) {
							if (user_param->report_per_port) {
								user_param->iters_per_port[user_param->port_by_qp[qp_index]] += user_param->cq_mod;
							}
							user_param->iters += user_param->cq_mod;
						}
					}

					} else if (ne < 0) {
						fprintf(stderr, "poll CQ failed %d\n",ne);
						return_value = FAILURE;
						goto cleaning;
					}

		}
	}
	if (user_param->noPeak == ON && user_param->test_type == ITERATIONS)
		user_param->tcompleted[0] = get_cycles();

cleaning:
	free(dyn_ctx);
	qp_hist_sync_duration(ctx, user_param);
	free(wc);
	return return_value;
}

struct dv_slot_lut_entry {
	uint64_t addr_offset;
	uint64_t atomic_target_offset;
	uint32_t chunk_id;
	uint8_t  chain_atomic;
};

int run_iter_bw_dv(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	uint64_t		totscnt = 0;
	uint64_t		totccnt = 0;
	int			i = 0;
	int			index;
	int			ne = 0;
	uint64_t		tot_iters;
	int			err = 0;
	struct ibv_wc		*wc = NULL;
	int			num_of_qps = user_param->num_of_qps;
	int			rate_limit_pps = 0;
	double			gap_time = 0;
	cycles_t		gap_cycles = 0;
	cycles_t		gap_deadline = 0;
	double			number_of_bursts = 0;
	int			burst_iter = 0;
	int			is_sending_burst = 0;
	int			cpu_mhz = 0;
	int			return_value = 0;
	int			qp_index;
	uint32_t		validation_slots_per_qp =
		user_param->validation_chunk_size * user_param->validation_chunks_per_qp;
	uint64_t		atomic_base_addr;
	struct dv_slot_lut_entry *dv_lut = NULL;

	struct dyn_poll_ctx *dyn_ctx = init_dyn_poll_ctx(user_param);
	if (!dyn_ctx) {
		fprintf(stderr, "Failed to allocate dynamic polling context\n");
		return FAILURE;
	}

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	ALLOCATE(wc, struct ibv_wc, dyn_ctx->config.max);

	/* Build per-slot lookup table: replaces multiply/divide/modulo in hot loop */
	dv_lut = malloc(validation_slots_per_qp * sizeof(*dv_lut));
	if (!dv_lut) {
		fprintf(stderr, "Failed to allocate DV slot lookup table\n");
		return_value = FAILURE;
		goto cleaning;
	}
	for (uint32_t s = 0; s < validation_slots_per_qp; s++) {
		dv_lut[s].addr_offset = (uint64_t)s * ctx->payload_size;
		dv_lut[s].chunk_id = s / user_param->validation_chunk_size;
		dv_lut[s].atomic_target_offset = (uint64_t)dv_lut[s].chunk_id * sizeof(uint64_t);
		dv_lut[s].chain_atomic = ((s + 1) % user_param->validation_chunk_size == 0) ? 1 : 0;
	}

	if (user_param->test_type == DURATION) {
		duration_param = user_param;
		duration_param->state = START_STATE;
		signal(SIGALRM, catch_alarm);
		if (user_param->margin > 0)
			alarm(user_param->margin);
		else
			catch_alarm(0);

		user_param->iters = 0;
	}

	if (user_param->duplex && (user_param->use_xrc || user_param->connection_type == DC))
		num_of_qps /= 2;

	tot_iters = (uint64_t)user_param->iters * num_of_qps;

	if (user_param->test_type == DURATION && user_param->state != START_STATE && user_param->margin > 0) {
		fprintf(stderr, "Failed: margin is not long enough (taking samples before warmup ends)\n");
		fprintf(stderr, "Please increase margin or decrease tx_depth\n");
		return_value = FAILURE;
		goto cleaning;
	}

	if (user_param->test_type == ITERATIONS && user_param->noPeak == ON)
		user_param->tposted[0] = get_cycles();

	if (user_param->rate_limit_type == SW_RATE_LIMIT) {
		switch (user_param->rate_units) {
			case MEGA_BYTE_PS:
				rate_limit_pps = ((double)(user_param->rate_limit) / user_param->size) * 1048576;
				break;
			case GIGA_BIT_PS:
				rate_limit_pps = ((double)(user_param->rate_limit) / (user_param->size * 8)) * 1000000000;
				break;
			case PACKET_PS:
				rate_limit_pps = user_param->rate_limit;
				break;
			default:
				fprintf(stderr, " Failed: Unknown rate limit units\n");
				return_value = FAILURE;
				goto cleaning;
		}
		cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
		if (cpu_mhz <= 0) {
			fprintf(stderr, "Failed: couldn't acquire cpu frequency for rate limiter.\n");
		}
		number_of_bursts = (double)rate_limit_pps / (double)user_param->burst_size;
		gap_time = 1000000 * (1.0 / number_of_bursts);
		gap_cycles = cpu_mhz * gap_time;
	}

	gap_deadline = get_cycles();
	atomic_base_addr = ctx->wr[num_of_qps].wr.atomic.remote_addr;

	while (totscnt < tot_iters || totccnt < tot_iters ||
		(user_param->test_type == DURATION && user_param->state != END_STATE)) {

		for (index = 0; index < num_of_qps; index++) {
			if (user_param->rate_limit_type == SW_RATE_LIMIT && is_sending_burst == 0) {
				if (gap_deadline > get_cycles())
					continue;
				gap_deadline = gap_deadline + gap_cycles;
				is_sending_burst = 1;
				burst_iter = 0;
			}

			int recv_off = ctx->current_remote_recv_offset[index];
			int send_off = ctx->current_send_buffer_offset[index];
			uint64_t send_addr_offset = (uint64_t)send_off * ctx->payload_size;
			uint32_t qp_tail_base = index * user_param->validation_chunks_per_qp;
			int qp_sge_base = index * validation_slots_per_qp;

			while ((ctx->scnt[index] < user_param->iters || user_param->test_type == DURATION) &&
					(ctx->scnt[index] + user_param->post_list) <= (user_param->tx_depth + ctx->ccnt[index]) &&
					!((user_param->rate_limit_type == SW_RATE_LIMIT) && is_sending_burst == 0)) {

				if (ctx->send_rcredit) {
					uint32_t swindow = ctx->scnt[index] + user_param->post_list - ctx->credit_buf[index];
					if (swindow >= user_param->rx_depth)
						break;
				}
				if (user_param->post_list == 1 && (ctx->scnt[index] % user_param->cq_mod == 0 && user_param->cq_mod > 1)
					&& !(ctx->scnt[index] == (user_param->iters - 1) && user_param->test_type == ITERATIONS)) {

					ctx->wr[index].send_flags &= ~IBV_SEND_SIGNALED;
				}

				if (user_param->noPeak == OFF)
					user_param->tposted[totscnt] = get_cycles();

				if (user_param->test_type == DURATION && user_param->state == END_STATE)
					break;

				struct dv_slot_lut_entry *slot = &dv_lut[recv_off];

				if (user_param->verb == WRITE) {
					ctx->wr[index].wr.rdma.remote_addr = ctx->rem_addr[index] + slot->addr_offset;
					ctx->wr[index].sg_list = &ctx->sge_list[send_off];
				} else {
					ctx->wr[index].sg_list = &ctx->sge_list[qp_sge_base + recv_off];
					ctx->wr[index].wr.rdma.remote_addr = ctx->rem_addr[index] + send_addr_offset;
				}

				if (slot->chain_atomic) {
					struct ibv_send_wr *atomic_wr = &ctx->wr[index + num_of_qps];
					uint64_t tail_idx = qp_tail_base + slot->chunk_id;
					atomic_wr->wr.atomic.remote_addr =
						atomic_base_addr + tail_idx * sizeof(uint64_t);
					if (user_param->verb == READ)
						atomic_wr->sg_list = &ctx->atomic_sge_list[tail_idx];
					else
						atomic_wr->sg_list = &ctx->atomic_sge_list[index];
					ctx->wr[index].next = atomic_wr;
				} else {
					ctx->wr[index].next = NULL;
				}

				err = post_send_method(ctx, index, user_param);
				if (err) {
					fprintf(stderr, "Couldn't post send: qp %d scnt=%lu || err=%d tx_depth=%d\n",
						index, ctx->scnt[index], err, user_param->tx_depth);
					return_value = FAILURE;
					goto cleaning;
				}

				ctx->scnt[index] += user_param->post_list;
				totscnt += user_param->post_list;

				if (++recv_off == (int)validation_slots_per_qp) {
					recv_off = 0;
					if (++send_off == 3)
						send_off = 0;
					send_addr_offset = (uint64_t)send_off * ctx->payload_size;
				}

				if (user_param->post_list == 1 &&
						(ctx->scnt[index] % user_param->cq_mod == user_param->cq_mod - 1 ||
							(user_param->test_type == ITERATIONS && ctx->scnt[index] == user_param->iters - 1))) {
					ctx->wr[index].send_flags |= IBV_SEND_SIGNALED;
				}

				if (user_param->rate_limit_type == SW_RATE_LIMIT) {
					burst_iter += user_param->post_list;
					if (burst_iter >= user_param->burst_size)
						is_sending_burst = 0;
				}
			}

			ctx->current_remote_recv_offset[index] = recv_off;
			ctx->current_send_buffer_offset[index] = send_off;
		}

		if (totccnt < tot_iters || (user_param->test_type == DURATION && totccnt < totscnt)) {
			if (user_param->use_event && ne == 0) {
				if (ctx_notify_events(ctx->send_channel)) {
					fprintf(stderr, "Couldn't request CQ notification\n");
					return_value = FAILURE;
					goto cleaning;
				}
			}

			ne = poll_completions(
				ctx->send_cq,
				wc,
				dyn_ctx,
				totccnt,
				&user_param->dynamic_cqe_poll);

			if (ne > 0) {
				for (i = 0; i < ne; i++) {
					qp_index = (int)get_wr_id_qp_index(wc[i].wr_id);

					if (wc[i].status != IBV_WC_SUCCESS) {
						NOTIFY_COMP_ERROR_SEND(wc[i], totscnt, totccnt);
						return_value = FAILURE;
						goto cleaning;
					}
					int fill = user_param->cq_mod;
					if (user_param->fill_count && ctx->ccnt[qp_index] + user_param->cq_mod > user_param->iters) {
						fill = user_param->iters - ctx->ccnt[qp_index];
					}
					ctx->ccnt[qp_index] += fill;
					totccnt += fill;

					if (user_param->noPeak == OFF) {
						if (totccnt > tot_iters)
							user_param->tcompleted[user_param->iters * num_of_qps - 1] = get_cycles();
						else
							user_param->tcompleted[totccnt - 1] = get_cycles();
					}

					if (user_param->test_type == DURATION && user_param->state == SAMPLE_STATE) {
						if (user_param->report_per_port) {
							user_param->iters_per_port[user_param->port_by_qp[qp_index]] += user_param->cq_mod;
						}
						user_param->iters += user_param->cq_mod;
					}
				}
			} else if (ne < 0) {
				fprintf(stderr, "poll CQ failed %d\n", ne);
				return_value = FAILURE;
				goto cleaning;
			}
		}
	}
	if (user_param->noPeak == ON && user_param->test_type == ITERATIONS)
		user_param->tcompleted[0] = get_cycles();

cleaning:
	free(dv_lut);
	free(dyn_ctx);
	free(wc);
	return return_value;
}

/******************************************************************************
 *
 ******************************************************************************/
static inline void set_on_first_rx_packet(struct perftest_parameters *user_param)
{
	if (user_param->test_type == DURATION) {

		duration_param=user_param;
		user_param->iters=0;
		duration_param->state = START_STATE;
		signal(SIGALRM, catch_alarm);
		if (user_param->margin > 0)
			alarm(user_param->margin);
		else
			catch_alarm(0);

	} else if (user_param->tst == BW) {
		user_param->tposted[0] = get_cycles();
	}
}

static __always_inline int recv_poll_count(struct pingpong_context *ctx,
					   struct perftest_parameters *user_param,
					   uint64_t total, uint64_t current, int polled)
{
	if (polled <= 0 || !ctx->active_recv_qps || user_param->test_type != ITERATIONS ||
	    (uint64_t)polled <= total - current)
		return polled;
	if (user_param->use_promiscuous || user_param->use_sniffer)
		return (int)(total - current);
	fprintf(stderr, "Unexpected extra receive completions: total=%lu completed=%lu polled=%d\n",
		total, current, polled);
	return -1;
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_bw_server(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	uint64_t		rcnt = 0;
	int 			ne = 0;
	int			i;
	uint64_t		tot_iters;
	uint64_t                *rcnt_for_qp = NULL;
	uint64_t                *unused_recv_for_qp = NULL;
	uint64_t                *posted_per_qp = NULL;
	struct ibv_wc 		*wc          = NULL;
	struct ibv_recv_wr  	*bad_wr_recv = NULL;
	struct ibv_wc 		*swc = NULL;
	long 			*scredit_for_qp = NULL;
	int 			tot_scredit = 0;
	int 			firstRx = 1;
	int 			return_value = 0;
	int			qp_index;
	int			recv_flows_index = 0;
	uintptr_t		primary_recv_addr = ctx->recv_sge_list[0].addr;
	int			recv_flows_burst = 0;
	int			address_flows_offset =0;
	bool		with_imm_data = false;
	bool		verify_imm_data = false;
	uint32_t	expected_imm_data = htobe32(DEF_IMM);
	bool			unlimited_repost = user_param->test_type == DURATION ||
						   (ctx->active_recv_qps && user_param->num_of_qps > 1);
	uint32_t		recv_offset;
	uint32_t		data_length;
	uint64_t		expected_data_addr;
	uint64_t		actual_data_addr;

	if (qp_hist_init_context(ctx, user_param))
		return FAILURE;

	struct dyn_poll_ctx *dyn_ctx = init_dyn_poll_ctx(user_param);
	if (!dyn_ctx) {
		fprintf(stderr, "Failed to allocate dynamic polling context\n");
		return FAILURE;
	}

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	if (user_param->verb == SEND_IMM || user_param->verb == WRITE_IMM) {
		with_imm_data = true;
		verify_imm_data = IMM_DATA_VERIFIABLE(user_param);
	}

	ALLOCATE(wc ,struct ibv_wc ,dyn_ctx->config.max);
	ALLOCATE(swc ,struct ibv_wc ,user_param->tx_depth);

	ALLOCATE(rcnt_for_qp,uint64_t,user_param->num_of_qps);
	memset(rcnt_for_qp,0,sizeof(uint64_t)*user_param->num_of_qps);

	/* Number of receive WQEs available to be posted per QP.
	 * Start with zero as all receive buffers are pre-posted.
	 * Useful for recv_post_list mode. */
	ALLOCATE(unused_recv_for_qp, uint64_t, user_param->num_of_qps);
	memset(unused_recv_for_qp, 0, sizeof(uint64_t) * user_param->num_of_qps);

	ALLOCATE(scredit_for_qp,long,user_param->num_of_qps);
	memset(scredit_for_qp,0,sizeof(long)*user_param->num_of_qps);

	ALLOCATE(posted_per_qp, uint64_t, user_param->num_of_qps);
	for (i = 0; i < user_param->num_of_qps; i++)
		posted_per_qp[i] = ctx->rposted;

	tot_iters = (uint64_t)user_param->iters*user_param->num_of_qps;

	if (user_param->test_type == ITERATIONS) {
		check_alive_data.is_events = user_param->use_event;
		signal(SIGALRM, check_alive);
		alarm(60);
	}

	check_alive_data.g_total_iters = tot_iters;

	while (rcnt < tot_iters || (user_param->test_type == DURATION && user_param->state != END_STATE)) {
		qp_hist_sync_duration(ctx, user_param);

		if (user_param->use_event) {
			if (ctx_notify_events(ctx->recv_channel)) {
				fprintf(stderr ," Failed to notify events to CQ\n");
				return_value = FAILURE;
				goto cleaning;
			}
		}

		do {
			if (user_param->test_type == DURATION && user_param->state == END_STATE)
				break;

			/* Dynamic CQE poll size adaptation */
			ne = poll_completions(
				ctx->recv_cq,
				wc,
				dyn_ctx,
				rcnt,
				&user_param->dynamic_cqe_poll);

			ne = recv_poll_count(ctx, user_param, tot_iters, rcnt, ne);
			if (ne > 0) {
				if (firstRx) {
					set_on_first_rx_packet(user_param);
					firstRx = 0;
				}

				for (i = 0; i < ne; i++) {
					qp_index = (int)get_wr_id_qp_index(wc[i].wr_id);
					if (wc[i].status != IBV_WC_SUCCESS) {
						NOTIFY_COMP_ERROR_RECV(wc[i],rcnt_for_qp[qp_index]);
						return_value = FAILURE;
						goto cleaning;
					}

					if (validation_is_sync(user_param->data_validation)) {
						if (!(wc[i].wc_flags & IBV_WC_WITH_IMM)) {
							NOTIFY_COMP_FLAGS_MISMATCH_RECV(wc[i], IBV_WC_WITH_IMM, rcnt);
							return_value = FAILURE;
							goto cleaning;
						}

						recv_offset = wc[i].imm_data;
						data_length = wc[i].byte_len;
						expected_data_addr = (uint64_t)ctx->validation_buf[qp_index] + recv_offset;
						if (user_param->verb == SEND_IMM)
							actual_data_addr = ctx->recv_sge_list[(int)get_wr_index(wc[i].wr_id)].addr;
						else
							actual_data_addr =  ctx->rx_buffer_addr[qp_index] + recv_offset;

						if (user_param->connection_type == UD) {
							actual_data_addr += UD_ADDITION;
							data_length -= UD_ADDITION;
						}

						if (memcmp((void*)expected_data_addr, (void*)actual_data_addr, data_length)) {
							fprintf(stderr, "Data validation comparison failed, creating dump file.\n");
							dump_validation_failure_debug_info(ctx, user_param, expected_data_addr,
										   actual_data_addr, data_length, recv_offset, qp_index);
							return_value = FAILURE;
							goto cleaning;
						}
					} else if (with_imm_data) {
						if (!(wc[i].wc_flags & IBV_WC_WITH_IMM)) {
							NOTIFY_COMP_FLAGS_MISMATCH_RECV(wc[i], IBV_WC_WITH_IMM, rcnt);
							return_value = FAILURE;
							goto cleaning;
						}

						if (verify_imm_data && wc[i].imm_data != expected_imm_data) {
							NOTIFY_COMP_IMM_MISMATCH_RECV(wc[i], expected_imm_data, rcnt_for_qp[qp_index]);
							return_value = FAILURE;
							goto cleaning;
						}
					}

					rcnt_for_qp[qp_index]++;
					rcnt++;
					unused_recv_for_qp[qp_index]++;
					check_alive_data.current_totrcnt = rcnt;

					if (user_param->test_type==DURATION && user_param->state == SAMPLE_STATE) {
						if (record_rx(ctx,
							   user_param,
							   &wc[i])) {
							return_value = FAILURE;
							goto cleaning;
						}
						if (user_param->report_per_port) {
							user_param->iters_per_port[user_param->port_by_qp[qp_index]]++;
						}
						user_param->iters++;
					}
					//coverity[uninit_use]
					if ((unlimited_repost ||
					     posted_per_qp[qp_index] + user_param->recv_post_list <= user_param->iters) &&
					    unused_recv_for_qp[qp_index] >= user_param->recv_post_list && !user_param->use_unsolicited_write) {
						if (user_param->use_srq) {
							if (ibv_post_srq_recv(ctx->srq, &ctx->rwr[qp_index * user_param->recv_post_list], &bad_wr_recv)) {
								fprintf(stderr, "Couldn't post recv SRQ. QP = %d: counter=%lu\n", (int)wc[i].qp_num,rcnt);
								return_value = FAILURE;
								goto cleaning;
							}

						} else {
							if (ibv_post_recv(ctx->qp[qp_index], &ctx->rwr[qp_index * user_param->recv_post_list], &bad_wr_recv)) {
								fprintf(stderr, "Couldn't post recv Qp=%d rcnt=%lu\n",(int)wc[i].qp_num,rcnt_for_qp[qp_index]);
								return_value = 15;
								goto cleaning;
							}
						}
						unused_recv_for_qp[qp_index] -= user_param->recv_post_list;

						if (user_param->flows != DEF_FLOWS) {
							if (++recv_flows_burst == user_param->flows_burst) {
								recv_flows_burst = 0;
								if (++recv_flows_index == user_param->flows)
									recv_flows_index = 0;
								address_flows_offset = recv_flows_index * ctx->cycle_buffer;
								ctx->recv_sge_list[0].addr = primary_recv_addr + address_flows_offset;
							}
						}
						if (SIZE(user_param->connection_type,user_param->size,!(int)user_param->machine) <= (ctx->cycle_buffer / 2) &&
								user_param->recv_post_list == 1) {
							increase_loc_addr(ctx->rwr[(int)get_wr_index(wc[i].wr_id)].sg_list,
									user_param->size,
									posted_per_qp[qp_index],
									ctx->rx_buffer_addr[qp_index] + address_flows_offset,
									user_param->connection_type,ctx->cache_line_size,ctx->cycle_buffer);
						}
						posted_per_qp[qp_index] += user_param->recv_post_list;
					}

					if (ctx->send_rcredit) {
						int credit_cnt = rcnt_for_qp[qp_index]%user_param->rx_depth;

						if (credit_cnt%ctx->credit_cnt == 0) {
							struct ibv_send_wr *bad_wr = NULL;
							int sne = 0, j = 0, swc_qp_index;
							ctx->ctrl_buf[qp_index] = rcnt_for_qp[qp_index];

							while (scredit_for_qp[qp_index] == user_param->tx_depth) {
								sne = ibv_poll_cq(ctx->send_cq,user_param->tx_depth,swc);
								if (sne > 0) {
									for (j = 0; j < sne; j++) {
										swc_qp_index = get_wr_id_qp_index(swc[j].wr_id);
										if (swc[j].status != IBV_WC_SUCCESS) {
											fprintf(stderr, "Poll send CQ error status=%u qp %d credit=%lu scredit=%ld\n",
													swc[j].status,(int)swc[j].qp_num,
													rcnt_for_qp[swc_qp_index],scredit_for_qp[swc_qp_index]);
											return_value = FAILURE;
											goto cleaning;
										}
										scredit_for_qp[swc_qp_index]--;
										tot_scredit--;
									}
								} else if (sne < 0) {
									fprintf(stderr, "Poll send CQ failed ne=%d\n",sne);
									return_value = FAILURE;
									goto cleaning;
								}
							}
							if (ibv_post_send(ctx->qp[qp_index],&ctx->ctrl_wr[qp_index],&bad_wr)) {
								fprintf(stderr,"Couldn't post send qp %d credit = %lu\n",
										(int)wc[i].qp_num,rcnt_for_qp[qp_index]);
								return_value = FAILURE;
								goto cleaning;
							}
							scredit_for_qp[qp_index]++;
							tot_scredit++;
						}
					}
				}
			}

		} while (ne > 0);

		if (ne < 0) {
			fprintf(stderr, "Poll Receive CQ failed %d\n", ne);
			return_value = FAILURE;
			goto cleaning;
		}
		else if (ne == 0) {
			if (check_alive_data.to_exit) {
				user_param->check_alive_exited = 1;
				return_value = FAILURE;
				goto cleaning;
			}
		}

	}
	if (user_param->test_type == ITERATIONS)
		user_param->tcompleted[0] = get_cycles();

cleaning:
	qp_hist_sync_duration(ctx, user_param);
	if (ctx->send_rcredit) {
		if (clean_scq_credit(tot_scredit, ctx, user_param))
			return_value = FAILURE;
	}
	free(dyn_ctx);
	check_alive_data.last_totrcnt=0;
	free(wc);
	free(rcnt_for_qp);
	free(swc);
	free(scredit_for_qp);
	free(unused_recv_for_qp);
	free(posted_per_qp);

	return return_value;
}
/******************************************************************************
 *
 ******************************************************************************/

// Signal flag and handler for proper exit when running infinitely
volatile sig_atomic_t sigint_flag = 0;

void handle_sigint(int sig) {
    sigint_flag = 1;
}

int run_iter_bw_infinitely(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t		totscnt = 0;
	uint64_t		totccnt = 0;
	int 			i = 0;
	int 			index, ne;
	int 			err = 0;
	int			qp_index;
	uint64_t		*scnt_for_qp = NULL;
	struct ibv_wc 		*wc = NULL;
	int 			num_of_qps = user_param->num_of_qps;
	int 			return_value = 0;
	int			send_flows_index = 0;
	int			address_offset = 0;
	int			flows_burst_iter = 0;

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	struct dyn_poll_ctx *dyn_ctx = init_dyn_poll_ctx(user_param);
	if (!dyn_ctx) {
		fprintf(stderr, "Failed to allocate dynamic polling context\n");
		return FAILURE;
	}

	ALLOCATE(wc ,struct ibv_wc ,dyn_ctx->config.max);
	ALLOCATE(scnt_for_qp,uint64_t,user_param->num_of_qps);
	memset(scnt_for_qp,0,sizeof(uint64_t)*user_param->num_of_qps);

	duration_param=user_param;

	pthread_t print_thread;
	if (pthread_create(&print_thread, NULL, &handle_signal_print_thread,(void*)&user_param->duration) != 0){
		printf("Fail to create thread \n");
		free(wc);
		free(scnt_for_qp);
		return FAILURE;
	}

	if (!user_param->duplex && !has_recv_comp(user_param->verb)) {
		signal(SIGINT, handle_sigint);
	}

	user_param->iters = 0;
	user_param->last_iters = 0;

	/* Will be 0, in case of Duration (look at force_dependencies or in the exp above) */
	if (user_param->duplex && (user_param->use_xrc || user_param->connection_type == DC))
		num_of_qps /= 2;

	user_param->tposted[0] = get_cycles();

	/* main loop for posting */
	while (1) {
	/* main loop to run over all the qps and post each time n messages */
		for (index = 0 ; index < num_of_qps ; index++) {

			while ((ctx->scnt[index] - ctx->ccnt[index] + user_param->post_list) <= user_param->tx_depth) {
				if (ctx->send_rcredit) {
					uint32_t swindow = scnt_for_qp[index] + user_param->post_list - ctx->credit_buf[index];
					if (swindow >= user_param->rx_depth)
						break;
				}

				if (user_param->post_list == 1 && (ctx->scnt[index] % user_param->cq_mod == 0 && user_param->cq_mod > 1)) {
					ctx->wr[index].send_flags &= ~IBV_SEND_SIGNALED;
				}

			err = post_send_method(ctx, index, user_param);
			if (err) {
				fprintf(stderr,"Couldn't post send: %d scnt=%lu \n",index,ctx->scnt[index]);
				return_value = FAILURE;
				goto cleaning;
			}

			/* if we have more than single flow and the burst iter is the last one */
			if (user_param->flows != DEF_FLOWS) {
				if (++flows_burst_iter == user_param->flows_burst) {
					flows_burst_iter = 0;
					/* inc the send_flows_index and update the address */
					if (++send_flows_index == user_param->flows)
						send_flows_index = 0;
					address_offset = send_flows_index * ctx->flow_buff_size;
					ctx->sge_list[index * user_param->post_list].addr =
						ctx->my_addr[index] + address_offset;
				}
			}

			/* in multiple flow scenarios we will go to next cycle buffer address in the main buffer*/
			if (user_param->post_list == 1 && user_param->size <= (ctx->cycle_buffer / 2)) {
					increase_loc_addr(ctx->wr[index].sg_list,user_param->size, ctx->scnt[index],
							ctx->my_addr[index] + address_offset , 0, ctx->cache_line_size,
							ctx->cycle_buffer);

				if (user_param->verb != SEND && user_param->verb != SEND_IMM) {
					increase_rem_addr(&ctx->wr[index], user_param->size,
							ctx->scnt[index], ctx->rem_addr[index], user_param->verb,
							ctx->cache_line_size, ctx->cycle_buffer);
				}
			}

			ctx->scnt[index] += user_param->post_list;
			scnt_for_qp[index] += user_param->post_list;
			totscnt += user_param->post_list;

				/* ask for completion on this wr */
				if (user_param->post_list == 1 &&
						(ctx->scnt[index]%user_param->cq_mod == user_param->cq_mod - 1 ||
							(user_param->test_type == ITERATIONS && ctx->scnt[index] == user_param->iters - 1))) {
					ctx->wr[index].send_flags |= IBV_SEND_SIGNALED;
				}
			}
		}
		if (totccnt < totscnt) {
			ne = poll_completions(
				ctx->send_cq,
				wc,
				dyn_ctx,
				totccnt,
				&user_param->dynamic_cqe_poll);

			if (ne > 0) {

				for (i = 0; i < ne; i++) {
					qp_index = (int)get_wr_id_qp_index(wc[i].wr_id);
					if (wc[i].status != IBV_WC_SUCCESS) {
						NOTIFY_COMP_ERROR_SEND(wc[i],ctx->scnt[qp_index],ctx->scnt[qp_index]);
						return_value = FAILURE;
						goto cleaning;
					}
					user_param->iters += user_param->cq_mod;
					totccnt += user_param->cq_mod;
					ctx->ccnt[qp_index] += user_param->cq_mod;
				}

			} else if (ne < 0) {
				fprintf(stderr, "poll CQ failed %d\n",ne);
				return_value = FAILURE;
				goto cleaning;
			}
		}

		if (sigint_flag) {
			printf("\n User stopped traffic\n");
			goto cleaning;
		}
	}
cleaning:
	free(dyn_ctx);
	free(scnt_for_qp);
	free(wc);
	return return_value;
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_bw_infinitely_server(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	int 			i,ne;
	struct ibv_wc 		*wc          = NULL;
	struct ibv_wc 		*swc         = NULL;
	struct ibv_recv_wr 	*bad_wr_recv = NULL;
	uint64_t                *rcnt_for_qp = NULL;
	uint64_t                *ccnt_for_qp = NULL;
	uint64_t                *unused_recv_for_qp = NULL;
	int                     *scredit_for_qp = NULL;
	int 			return_value = 0;
	int 			qp_index;
	bool			with_imm_data = false;
	bool			verify_imm_data = false;
	uint32_t		expected_imm_data = htobe32(DEF_IMM);
	uint64_t                *posted_per_qp = NULL;
	int			recv_flows_index = 0;
	uintptr_t		primary_recv_addr = ctx->recv_sge_list[0].addr;
	int			recv_flows_burst = 0;
	int			address_flows_offset = 0;

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	if (user_param->verb == SEND_IMM || user_param->verb == WRITE_IMM) {
		with_imm_data = true;
		verify_imm_data = IMM_DATA_VERIFIABLE(user_param);
	}

	struct dyn_poll_ctx *dyn_ctx = init_dyn_poll_ctx(user_param);
	if (!dyn_ctx) {
		fprintf(stderr, "Failed to allocate dynamic polling context\n");
		return FAILURE;
	}

	ALLOCATE(wc ,struct ibv_wc ,dyn_ctx->config.max);
	ALLOCATE(swc ,struct ibv_wc ,user_param->tx_depth);

	ALLOCATE(rcnt_for_qp,uint64_t,user_param->num_of_qps);
	memset(rcnt_for_qp,0,sizeof(uint64_t)*user_param->num_of_qps);

	ALLOCATE(ccnt_for_qp,uint64_t,user_param->num_of_qps);
	memset(ccnt_for_qp,0,sizeof(uint64_t)*user_param->num_of_qps);

	/* Number of receive WQEs available to be posted per QP.
	 * Start with zero as all receive buffers are pre-posted.
	 * Useful for recv_post_list mode. */
	ALLOCATE(unused_recv_for_qp, uint64_t, user_param->num_of_qps);
	memset(unused_recv_for_qp, 0, sizeof(uint64_t) * user_param->num_of_qps);

	ALLOCATE(scredit_for_qp,int,user_param->num_of_qps);
	memset(scredit_for_qp,0,sizeof(int)*user_param->num_of_qps);

	ALLOCATE(posted_per_qp, uint64_t, user_param->num_of_qps);
	for (i = 0; i < user_param->num_of_qps; i++)
		posted_per_qp[i] = ctx->rposted;

	duration_param=user_param;
	pthread_t print_thread;
	if (pthread_create(&print_thread, NULL, &handle_signal_print_thread, (void *)&user_param->duration) != 0)
	{
		printf("Fail to create thread \n");
		return_value = FAILURE;
		goto cleaning;
	}

	user_param->iters = 0;
	user_param->last_iters = 0;
	user_param->tposted[0] = get_cycles();

	while (1) {

		ne = poll_completions(
			ctx->recv_cq,
			wc,
			dyn_ctx,
			user_param->iters,
			&user_param->dynamic_cqe_poll);

		if (ne > 0) {

			for (i = 0; i < ne; i++) {
				qp_index = (int)get_wr_id_qp_index(wc[i].wr_id);
				if (wc[i].status != IBV_WC_SUCCESS) {
					fprintf(stderr,"A completion with Error in run_infinitely_bw_server function");
					return_value = FAILURE;
					goto cleaning;
				}

				if (with_imm_data) {
					if (!(wc[i].wc_flags & IBV_WC_WITH_IMM)) {
						fprintf(stderr, "A completion with flags mismatch in run_infinitely_bw_server function");
						return_value = FAILURE;
						goto cleaning;
					}

					if (verify_imm_data && wc[i].imm_data != expected_imm_data) {
						fprintf(stderr, "A completion with immediate data 0x%x instead of 0x%x in run_infinitely_bw_server function",
							be32toh(wc[i].imm_data), DEF_IMM);
						return_value = FAILURE;
						goto cleaning;
					}
				}

				user_param->iters++;
				unused_recv_for_qp[qp_index]++;
				if (unused_recv_for_qp[qp_index] >= user_param->recv_post_list && !user_param->use_unsolicited_write) {
					if (user_param->use_srq) {
						if (ibv_post_srq_recv(ctx->srq, &ctx->rwr[qp_index * user_param->recv_post_list],&bad_wr_recv)) {
							fprintf(stderr, "Couldn't post recv SRQ. QP = %d:\n",(int)wc[i].qp_num);
							return_value = FAILURE;
							goto cleaning;
						}

					} else {
						if (ibv_post_recv(ctx->qp[qp_index],&ctx->rwr[qp_index * user_param->recv_post_list],&bad_wr_recv)) {
							fprintf(stderr, "Couldn't post recv Qp=%d\n",(int)wc[i].qp_num);
							return_value = 15;
							goto cleaning;
						}
					}
					unused_recv_for_qp[qp_index] -= user_param->recv_post_list;

					if (user_param->flows != DEF_FLOWS) {
						if (++recv_flows_burst == user_param->flows_burst) {
							recv_flows_burst = 0;
							if (++recv_flows_index == user_param->flows)
								recv_flows_index = 0;
							address_flows_offset = recv_flows_index * ctx->cycle_buffer;
							ctx->recv_sge_list[0].addr = primary_recv_addr + address_flows_offset;
						}
					}
					if (SIZE(user_param->connection_type,user_param->size,!(int)user_param->machine) <= (ctx->cycle_buffer / 2) &&
							user_param->recv_post_list == 1) {
						increase_loc_addr(ctx->rwr[(int)get_wr_index(wc[i].wr_id)].sg_list,
								user_param->size,
								posted_per_qp[qp_index],
								ctx->rx_buffer_addr[qp_index] + address_flows_offset,
								user_param->connection_type,ctx->cache_line_size,ctx->cycle_buffer);
					}
					posted_per_qp[qp_index] += user_param->recv_post_list;
				}

				if (!user_param->use_srq && ctx->send_rcredit) {
					rcnt_for_qp[qp_index]++;
					scredit_for_qp[qp_index]++;

					if (scredit_for_qp[qp_index] == ctx->credit_cnt) {
						struct ibv_send_wr *bad_wr = NULL;
						ctx->ctrl_buf[qp_index] = rcnt_for_qp[qp_index];

						while (ccnt_for_qp[qp_index] == user_param->tx_depth) {
							int sne, j = 0, swc_qp_index;

							sne = ibv_poll_cq(ctx->send_cq,user_param->tx_depth,swc);
							if (sne > 0) {
								for (j = 0; j < sne; j++) {
									swc_qp_index = get_wr_id_qp_index(swc[j].wr_id);
									if (swc[j].status != IBV_WC_SUCCESS) {
										fprintf(stderr, "Poll send CQ error status=%u qp %d credit=%lu scredit=%lu\n",
												swc[j].status,(int)swc[j].qp_num,
												rcnt_for_qp[swc_qp_index],ccnt_for_qp[swc_qp_index]);
										return_value = FAILURE;
										goto cleaning;
									}
									ccnt_for_qp[swc_qp_index]--;
								}

							} else if (sne < 0) {
								fprintf(stderr, "Poll send CQ failed ne=%d\n",sne);
								return_value = FAILURE;
								goto cleaning;
							}
						}
						if (ibv_post_send(ctx->qp[qp_index],&ctx->ctrl_wr[qp_index],&bad_wr)) {
							fprintf(stderr,"Couldn't post send qp %d credit=%lu\n",
									(int)wc[i].qp_num,rcnt_for_qp[qp_index]);
							return_value = FAILURE;
							goto cleaning;
						}
						ccnt_for_qp[qp_index]++;
						scredit_for_qp[qp_index] = 0;
					}
				}
			}

		} else if (ne < 0) {
			fprintf(stderr, "Poll Receive CQ failed %d\n", ne);
			return_value = FAILURE;
			goto cleaning;
		}
	}

cleaning:
	free(dyn_ctx);
	free(wc);
	free(swc);
	free(rcnt_for_qp);
	free(ccnt_for_qp);
	free(unused_recv_for_qp);
	free(scredit_for_qp);
	free(posted_per_qp);
	return return_value;
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_bi(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)  {

	uint64_t 		totscnt    = 0;
	uint64_t 		totccnt    = 0;
	uint64_t 		totrcnt    = 0;
	int 			i,index      = 0;
	int			send_ne = 0;
	int			recv_ne = 0;
	int 			err = 0;
	uint64_t 		*rcnt_for_qp = NULL;
	uint64_t 		*unused_recv_for_qp = NULL;
	uint64_t		*posted_per_qp = NULL;
	uint64_t 		tot_iters = 0;
	uint64_t 		iters = 0;
	int 			tot_scredit = 0;
	int 			*scredit_for_qp = NULL;
	struct ibv_wc 		*wc = NULL;
	struct ibv_wc 		*wc_tx = NULL;
	struct ibv_recv_wr 	*bad_wr_recv = NULL;
	int 			num_of_qps = user_param->num_of_qps;
	/* This is to ensure SERVER will not start to send packets before CLIENT start the test. */
	int 			before_first_rx = ON;
	int 			return_value = 0;
	int 			qp_index;
	bool			with_imm_data = false;
	bool			verify_imm_data = false;
	uint32_t		expected_imm_data = htobe32(DEF_IMM);
	bool			unlimited_repost = user_param->test_type == DURATION ||
						   (ctx->active_recv_qps && user_param->num_of_qps > 1);

	if (qp_hist_init_context(ctx, user_param))
		return FAILURE;

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	if (user_param->verb == SEND_IMM || user_param->verb == WRITE_IMM) {
		with_imm_data = true;
		verify_imm_data = IMM_DATA_VERIFIABLE(user_param);
	}

	ALLOCATE(wc_tx,struct ibv_wc,user_param->cqe_poll);
	ALLOCATE(rcnt_for_qp,uint64_t,user_param->num_of_qps);
	ALLOCATE(scredit_for_qp,int,user_param->num_of_qps);
	ALLOCATE(wc,struct ibv_wc,user_param->rx_depth);

	memset(rcnt_for_qp,0,sizeof(uint64_t)*user_param->num_of_qps);
	memset(scredit_for_qp,0,sizeof(int)*user_param->num_of_qps);

	/* Number of receive WQEs available to be posted per QP.
	 * Start with zero as all receive buffers are pre-posted.
	 * Useful for recv_post_list mode. */
	ALLOCATE(unused_recv_for_qp, uint64_t, user_param->num_of_qps);
	memset(unused_recv_for_qp, 0, sizeof(uint64_t) * user_param->num_of_qps);

	ALLOCATE(posted_per_qp, uint64_t, user_param->num_of_qps);
	for (i = 0; i < user_param->num_of_qps; i++)
		posted_per_qp[i] = ctx->rposted;

	if (user_param->noPeak == ON)
		user_param->tposted[0] = get_cycles();

	/* This is a very important point. Since this function do RX and TX
	   in the same time, we need to give some priority to RX to avoid
	   deadlock in UC/UD test scenarios (Recv WQEs depleted due to fast TX) */
	if (user_param->machine == CLIENT) {

		before_first_rx = OFF;
		if (user_param->test_type == DURATION) {
			duration_param=user_param;
			user_param->iters=0;
			duration_param->state = START_STATE;
			signal(SIGALRM, catch_alarm);

			if (user_param->margin > 0 )
				alarm(user_param->margin);
			else
				catch_alarm(0); /* move to next state */
		}
	}

	if (user_param->test_type == ITERATIONS) {
		check_alive_data.is_events = user_param->use_event;
		signal(SIGALRM, check_alive);
		alarm(60);
	}


	if(user_param->duplex && (user_param->use_xrc || user_param->connection_type == DC))
		num_of_qps /= 2;

	tot_iters = (uint64_t)user_param->iters*num_of_qps;
	iters=user_param->iters;
	check_alive_data.g_total_iters = tot_iters;

	while ((user_param->test_type == DURATION &&
		user_param->state != END_STATE) || totscnt < tot_iters ||
	       totccnt < tot_iters || totrcnt < tot_iters) {
		qp_hist_sync_duration(ctx, user_param);

		for (index=0; index < num_of_qps; index++) {
			while (before_first_rx == OFF && (ctx->scnt[index] < iters || user_param->test_type == DURATION) &&
					((ctx->scnt[index] + scredit_for_qp[index] + user_param->post_list) <= (user_param->tx_depth + ctx->ccnt[index]))) {
				if (ctx->send_rcredit) {
					uint32_t swindow = ctx->scnt[index] + user_param->post_list - ctx->credit_buf[index];
					if (swindow >= user_param->rx_depth)
						break;
				}
				if (user_param->post_list == 1 && (ctx->scnt[index] % user_param->cq_mod == 0 && user_param->cq_mod > 1)
					&& !(ctx->scnt[index] == (user_param->iters - 1) && user_param->test_type == ITERATIONS)) {
					ctx->wr[index].send_flags &= ~IBV_SEND_SIGNALED;
				}
				if (user_param->noPeak == OFF)
					user_param->tposted[totscnt] = get_cycles();

				if (user_param->test_type == DURATION && duration_param->state == END_STATE)
					break;

				err = post_send_method(ctx, index, user_param);

				if (err) {
					fprintf(stderr,"Couldn't post send: qp %d scnt=%lu \n",index,ctx->scnt[index]);
					return_value = FAILURE;
					goto cleaning;
				}

				if (user_param->post_list == 1 && user_param->size <= (ctx->cycle_buffer / 2)) {
					increase_loc_addr(ctx->wr[index].sg_list,user_param->size,ctx->scnt[index],
						ctx->my_addr[index],0,ctx->cache_line_size,ctx->cycle_buffer);
				}

				ctx->scnt[index] += user_param->post_list;
				totscnt += user_param->post_list;

				if (user_param->post_list == 1 &&
					(ctx->scnt[index]%user_param->cq_mod == user_param->cq_mod - 1 ||
						(user_param->test_type == ITERATIONS && ctx->scnt[index] == iters-1))) {

					ctx->wr[index].send_flags |= IBV_SEND_SIGNALED;
				}
			}
		}
		/* Make sure all completions from previous event were polled before waiting for another */
		if (user_param->use_event && recv_ne == 0 && send_ne == 0) {
			if (ctx_notify_send_recv_events(ctx)) {
				return_value = FAILURE;
				goto cleaning;
			}
		}

		recv_ne = ibv_poll_cq(ctx->recv_cq, user_param->rx_depth, wc);

		recv_ne = recv_poll_count(ctx, user_param, tot_iters, totrcnt, recv_ne);
		if (recv_ne > 0) {

			if (user_param->machine == SERVER && before_first_rx == ON) {
				before_first_rx = OFF;
				if (user_param->test_type == DURATION) {
					duration_param=user_param;
					user_param->iters=0;
					duration_param->state = START_STATE;
					signal(SIGALRM, catch_alarm);
					if (user_param->margin > 0 )
						alarm(user_param->margin);
					else
						catch_alarm(0); /* move to next state */
				}
			}

			for (i = 0; i < recv_ne; i++) {
				qp_index = (int)get_wr_id_qp_index(wc[i].wr_id);
				if (wc[i].status != IBV_WC_SUCCESS) {
					NOTIFY_COMP_ERROR_RECV(wc[i],totrcnt);
					return_value = FAILURE;
					goto cleaning;
				}

				if (with_imm_data) {
					if (!(wc[i].wc_flags & IBV_WC_WITH_IMM)) {
						NOTIFY_COMP_FLAGS_MISMATCH_RECV(wc[i], IBV_WC_WITH_IMM, totrcnt);
						return_value = FAILURE;
						goto cleaning;
					}

					if (verify_imm_data && wc[i].imm_data != expected_imm_data) {
						NOTIFY_COMP_IMM_MISMATCH_RECV(wc[i], expected_imm_data, totrcnt);
						return_value = FAILURE;
						goto cleaning;
					}
				}

				rcnt_for_qp[qp_index]++;
				unused_recv_for_qp[qp_index]++;
				totrcnt++;
				check_alive_data.current_totrcnt = totrcnt;

				if (user_param->test_type==DURATION && user_param->state == SAMPLE_STATE) {
					if (record_rx(ctx,
						      user_param, &wc[i])) {
						return_value = FAILURE;
						goto cleaning;
					}
					if (user_param->report_per_port) {
						user_param->iters_per_port[user_param->port_by_qp[qp_index]]++;
					}
					user_param->iters++;
				}

				if ((unlimited_repost ||
				     posted_per_qp[qp_index] + user_param->recv_post_list <= user_param->iters) &&
				    unused_recv_for_qp[qp_index] >= user_param->recv_post_list && !user_param->use_unsolicited_write) {
					if (user_param->use_srq) {
						if (ibv_post_srq_recv(ctx->srq, &ctx->rwr[qp_index * user_param->recv_post_list],&bad_wr_recv)) {
							fprintf(stderr, "Couldn't post recv SRQ. QP = %d: counter=%d\n",(int)wc[i].qp_num,(int)totrcnt);
							return_value = FAILURE;
							goto cleaning;
						}

					} else {

						if (ibv_post_recv(ctx->qp[qp_index],&ctx->rwr[qp_index * user_param->recv_post_list],&bad_wr_recv)) {
							fprintf(stderr, "Couldn't post recv Qp=%d rcnt=%lu\n",(int)wc[i].qp_num,rcnt_for_qp[qp_index]);
							return_value = 15;
							goto cleaning;
						}
					}
					unused_recv_for_qp[qp_index] -= user_param->recv_post_list;
					//coverity[uninit_use]

					if (SIZE(user_param->connection_type,user_param->size,!(int)user_param->machine) <= (ctx->cycle_buffer / 2) &&
							user_param->recv_post_list == 1) {
						increase_loc_addr(ctx->rwr[get_wr_index(wc[i].wr_id)].sg_list,
								user_param->size,
								posted_per_qp[qp_index],
								ctx->rx_buffer_addr[qp_index],user_param->connection_type,
								ctx->cache_line_size,ctx->cycle_buffer);
					}
					posted_per_qp[qp_index] += user_param->recv_post_list;
				}
				if (ctx->send_rcredit) {
					int credit_cnt = rcnt_for_qp[qp_index]%user_param->rx_depth;

					if (credit_cnt%ctx->credit_cnt == 0) {
						int sne = 0;
						struct ibv_wc credit_wc;
						struct ibv_send_wr *bad_wr = NULL;
						ctx->ctrl_buf[qp_index] = rcnt_for_qp[qp_index];

						while ((ctx->scnt[qp_index] + scredit_for_qp[qp_index]) >= (user_param->tx_depth + ctx->ccnt[qp_index])) {
							sne = ibv_poll_cq(ctx->send_cq, 1, &credit_wc);
							if (sne > 0) {
								if (credit_wc.status != IBV_WC_SUCCESS) {
									fprintf(stderr, "Poll send CQ error status=%u qp %d credit=%lu scredit=%d\n",
											credit_wc.status,(int)credit_wc.qp_num,
											rcnt_for_qp[get_wr_id_qp_index(credit_wc.wr_id)],scredit_for_qp[get_wr_id_qp_index(credit_wc.wr_id)]);
									return_value = FAILURE;
									goto cleaning;
								}

								//coverity[uninit_use]
								if (credit_wc.opcode == IBV_WC_RDMA_WRITE) {
									scredit_for_qp[get_wr_id_qp_index(credit_wc.wr_id)]--;
									tot_scredit--;
								} else  {
									totccnt += user_param->cq_mod;
									ctx->ccnt[(int)get_wr_id_qp_index(credit_wc.wr_id)] += user_param->cq_mod;

									if (user_param->noPeak == OFF) {
										if ((user_param->test_type == ITERATIONS && (totccnt > tot_iters)))
											user_param->tcompleted[tot_iters - 1] = get_cycles();
										else
											user_param->tcompleted[totccnt-1] = get_cycles();
									}
								  record_credit(
								    ctx,
								    user_param,
								    &credit_wc);
									if (user_param->test_type==DURATION && user_param->state == SAMPLE_STATE)
										user_param->iters += user_param->cq_mod;
								}
							} else if (sne < 0) {
								fprintf(stderr, "Poll send CQ ne=%d\n",sne);
								return_value = FAILURE;
								goto cleaning;
							}
						}
						if (ibv_post_send(ctx->qp[qp_index],&ctx->ctrl_wr[qp_index],&bad_wr)) {
							fprintf(stderr,"Couldn't post send: qp%u credit=%lu\n",wc[i].qp_num,rcnt_for_qp[qp_index]);
							return_value = FAILURE;
							goto cleaning;
						}
						scredit_for_qp[qp_index]++;
						tot_scredit++;
					}
				}
			}

		} else if (recv_ne < 0) {
			fprintf(stderr, "poll CQ failed %d\n", recv_ne);
			return_value = FAILURE;
			goto cleaning;
		}
		else {
			if (check_alive_data.to_exit) {
				user_param->check_alive_exited = 1;
				return_value = FAILURE;
				goto cleaning;
			}
		}

		send_ne = ibv_poll_cq(ctx->send_cq, user_param->cqe_poll, wc_tx);

		if (send_ne > 0) {
			for (i = 0; i < send_ne; i++) {
				if (wc_tx[i].status != IBV_WC_SUCCESS) {
					NOTIFY_COMP_ERROR_SEND(wc_tx[i],totscnt,totccnt);
					return_value = FAILURE;
					goto cleaning;
				}

				if (wc_tx[i].opcode == IBV_WC_RDMA_WRITE && user_param->verb != WRITE_IMM) {
					if (!ctx->send_rcredit) {
						fprintf(stderr, "Polled RDMA_WRITE completion without recv credit request\n");
						return_value = FAILURE;
						goto cleaning;
					}
					scredit_for_qp[get_wr_id_qp_index(wc_tx[i].wr_id)]--;
					tot_scredit--;
				} else  {
					qp_index = (int)get_wr_id_qp_index(wc_tx[i].wr_id);

					int fill = user_param->cq_mod;
					if (user_param->fill_count && ctx->ccnt[qp_index] + user_param->cq_mod > user_param->iters)
						fill = user_param->iters - ctx->ccnt[qp_index];

					ctx->ccnt[qp_index] += fill;
					totccnt += fill;

					if (user_param->noPeak == OFF) {

						if ((user_param->test_type == ITERATIONS && (totccnt > tot_iters)))
							user_param->tcompleted[tot_iters - 1] = get_cycles();
						else
							user_param->tcompleted[totccnt-1] = get_cycles();
					}

					if (user_param->test_type==DURATION && user_param->state == SAMPLE_STATE) {
						record_tx(ctx, user_param,
							  qp_index, fill);
						if (user_param->report_per_port) {
							user_param->iters_per_port[user_param->port_by_qp[(int)get_wr_id_qp_index(wc[i].wr_id)]] += user_param->cq_mod;
						}
						user_param->iters += user_param->cq_mod;
					}
				}
			}

		} else if (send_ne < 0) {
			fprintf(stderr, "poll CQ failed %d\n", send_ne);
			return_value = FAILURE;
			goto cleaning;
		}
	}

	if (user_param->noPeak == ON && user_param->test_type == ITERATIONS) {
		user_param->tcompleted[0] = get_cycles();
	}

	if (ctx->send_rcredit) {
		if (clean_scq_credit(tot_scredit, ctx, user_param)) {
			return_value = FAILURE;
			goto cleaning;
		}
	}

cleaning:
	qp_hist_sync_duration(ctx, user_param);
	check_alive_data.last_totrcnt=0;
	free(rcnt_for_qp);
	free(scredit_for_qp);
	free(wc);
	free(wc_tx);
	free(posted_per_qp);
	free(unused_recv_for_qp);
	return return_value;
}

/* One signaled WR of the test's message size, sent inline when it fits. */
static void prepare_lat_send_wr(struct pingpong_context *ctx,
		struct perftest_parameters *user_param)
{
	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	ctx->wr[0].sg_list->length = user_param->size;
	ctx->wr[0].send_flags = IBV_SEND_SIGNALED;

	if (user_param->size <= user_param->inline_size)
		ctx->wr[0].send_flags |= IBV_SEND_INLINE;
}

/* The alarm drives the state machine that opens the sample window once the
 * margin has passed. */
static void init_lat_duration(struct perftest_parameters *user_param)
{
	duration_param = user_param;
	duration_param->state = START_STATE;
	signal(SIGALRM, catch_alarm);
	user_param->iters = 0;

	if (user_param->margin > 0)
		alarm(user_param->margin);
	else
		catch_alarm(0);
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_lat_write(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t                scnt = 0;
	uint64_t                ccnt = 0;
	uint64_t                rcnt = 0;
	int                     ne = 0;
	int			err = 0;
	int 			poll_buf_offset = 0;
	volatile char           *poll_buf = NULL;
	volatile char           *post_buf = NULL;


	struct ibv_wc           wc;

	int 			cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
	int 			total_gap_cycles = user_param->latency_gap * cpu_mhz;
	cycles_t 		end_cycle, start_gap;

	prepare_lat_send_wr(ctx, user_param);

	if((user_param->use_xrc || user_param->connection_type == DC))
		poll_buf_offset = 1;

	post_buf = (char*)ctx->buf[0] + user_param->size - 1;
	poll_buf = (char*)ctx->buf[0] + (user_param->num_of_qps + poll_buf_offset)*BUFF_SIZE(ctx->size, ctx->cycle_buffer) + user_param->size - 1;

	if (user_param->test_type == DURATION)
		init_lat_duration(user_param);

	/* Done with setup. Start the test. */
	while (scnt < user_param->iters || ccnt < user_param->iters || rcnt < user_param->iters
			|| ((user_param->test_type == DURATION && user_param->state != END_STATE))) {

		if ((rcnt < user_param->iters || user_param->test_type == DURATION) && !(scnt < 1 && user_param->machine == SERVER)) {
			rcnt++;
			while (*poll_buf != (char)rcnt && user_param->state != END_STATE);
		}

		if (scnt < user_param->iters || user_param->test_type == DURATION) {

			if (user_param->latency_gap) {
				start_gap = get_cycles();
				end_cycle = start_gap + total_gap_cycles;
				while (get_cycles() < end_cycle) {
					continue;
				}
			}

			if (user_param->test_type == ITERATIONS)
				user_param->tposted[scnt] = get_cycles();

			*post_buf = (char)++scnt;

			err = post_send_method(ctx, 0, user_param);

			if (err) {
				fprintf(stderr,"Couldn't post send: scnt=%lu\n",scnt);
				return 1;
			}
		}

		if (user_param->test_type == DURATION && user_param->state == END_STATE)
			break;

		if (ccnt < user_param->iters || user_param->test_type == DURATION) {

			do { ne = ibv_poll_cq(ctx->send_cq, 1, &wc); } while (ne == 0 && !(user_param->test_type == DURATION && user_param->state == END_STATE));

			if(ne > 0) {

				if (wc.status != IBV_WC_SUCCESS) {
					//coverity[uninit_use_in_call]
					NOTIFY_COMP_ERROR_SEND(wc,scnt,ccnt);
					return 1;
				}

				ccnt++;
				if (user_param->test_type==DURATION && user_param->state == SAMPLE_STATE)
					user_param->iters++;

			} else if (ne < 0) {
				fprintf(stderr, "poll CQ failed %d\n", ne);
				return FAILURE;
			}
		}
	}
	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_lat_write_imm(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t                scnt = 0;
	uint64_t                ccnt = 0;
	uint64_t                rcnt = 0;
	int                     ne = 0;
	int			err = 0;

	int 			size_per_qp = (user_param->use_srq) ?
					user_param->rx_depth/user_param->num_of_qps : user_param->rx_depth;
	struct ibv_wc           wc;
	struct ibv_recv_wr 	*bad_wr_recv = NULL;
	bool                    verify_imm_data = IMM_DATA_VERIFIABLE(user_param);
	uint32_t                expected_imm_data = htobe32(DEF_IMM);


	int 			cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
	int 			total_gap_cycles = user_param->latency_gap * cpu_mhz;
	cycles_t 		end_cycle, start_gap;

	prepare_lat_send_wr(ctx, user_param);

	if (user_param->test_type == DURATION)
		init_lat_duration(user_param);

	/* Done with setup. Start the test. */
	while (scnt < user_param->iters || ccnt < user_param->iters || rcnt < user_param->iters
			|| ((user_param->test_type == DURATION && user_param->state != END_STATE))) {

		if ((rcnt < user_param->iters || user_param->test_type == DURATION) && !(scnt < 1 && user_param->machine == SERVER)) {
			rcnt++;

			if (user_param->use_event) {
				if (ctx_notify_events(ctx->recv_channel)) {
					fprintf(stderr , " Failed to notify events to CQ\n");
					return 1;
				}
			}

			/* Poll for a completion */
			do { ne = ibv_poll_cq(ctx->recv_cq, 1, &wc); } while (!user_param->use_event && ne == 0 && !(user_param->test_type == DURATION && user_param->state == END_STATE));
			if (ne > 0) {
				if (wc.status != IBV_WC_SUCCESS) {
					//coverity[uninit_use_in_call]
					NOTIFY_COMP_ERROR_SEND(wc,scnt,ccnt);
					return FAILURE;
				}

				if (!(wc.wc_flags & IBV_WC_WITH_IMM)) {
					//coverity[uninit_use_in_call]
					NOTIFY_COMP_FLAGS_MISMATCH_SEND(wc, IBV_WC_WITH_IMM, scnt, rcnt);
					return FAILURE;
				}

				if (verify_imm_data && wc.imm_data != expected_imm_data) {
					NOTIFY_COMP_IMM_MISMATCH_RECV(wc, expected_imm_data, rcnt);
					return FAILURE;
				}

				/*if we're in duration mode or there
				 * is enough space in the rx_depth,
				 * post that you received a packet.
				 */
				if ((user_param->test_type == DURATION || (rcnt + size_per_qp <= user_param->iters)) &&
				    !user_param->use_unsolicited_write) {
					if (user_param->use_srq) {
						if (ibv_post_srq_recv(ctx->srq, &ctx->rwr[get_wr_index(wc.wr_id)], &bad_wr_recv)) {
							fprintf(stderr, "Couldn't post recv SRQ. QP = %d: counter=%lu\n",(int)wc.qp_num, rcnt);
							return 1;
						}
					} else {
						if (ibv_post_recv(ctx->qp[get_wr_id_qp_index(wc.wr_id)], &ctx->rwr[get_wr_index(wc.wr_id)], &bad_wr_recv)) {
							fprintf(stderr, "Couldn't post recv: rcnt=%lu\n", rcnt);
							return 15;
						}
					}
				}
			} else if (ne < 0) {
				fprintf(stderr, "poll CQ failed %d\n", ne);
				return FAILURE;
			}
		}

		if (scnt < user_param->iters || user_param->test_type == DURATION) {

			if (user_param->latency_gap) {
				start_gap = get_cycles();
				end_cycle = start_gap + total_gap_cycles;
				while (get_cycles() < end_cycle) {
					continue;
				}
			}

			if (user_param->test_type == ITERATIONS)
				user_param->tposted[scnt] = get_cycles();

			++scnt;
			err = post_send_method(ctx, 0, user_param);

			if (err) {
				fprintf(stderr,"Couldn't post send: scnt=%lu\n",scnt);
				return 1;
			}
		}

		if (user_param->test_type == DURATION && user_param->state == END_STATE)
			break;

		if (ccnt < user_param->iters || user_param->test_type == DURATION) {

			if (user_param->use_event && ne == 0) {
				if (ctx_notify_events(ctx->send_channel)) {
					fprintf(stderr, "Couldn't request CQ notification\n");
					return 1;
				}
			}

			do { ne = ibv_poll_cq(ctx->send_cq, 1, &wc); } while (ne == 0);

			if(ne > 0) {

				if (wc.status != IBV_WC_SUCCESS) {
					//coverity[uninit_use_in_call]
					NOTIFY_COMP_ERROR_SEND(wc,scnt,ccnt);
					return 1;
				}

				ccnt++;
				if (user_param->test_type==DURATION && user_param->state == SAMPLE_STATE)
					user_param->iters++;

			} else if (ne < 0) {
				fprintf(stderr, "poll CQ failed %d\n", ne);
				return FAILURE;
			}
		}
	}
	return 0;
}

/* Interval reporting for a latency run_infinitely run. A reporter thread owns
 * the CPU sampling and printing, whose cost the traffic loop would otherwise
 * charge to the next interval. The traffic thread hands over a snapshot of an
 * interval that has already ended, between two iterations.
 */
struct lat_report_ctx {
	struct perftest_parameters	*user_param;

	pthread_t			thread;
	pthread_mutex_t			lock;
	pthread_cond_t			wake;

	/* Read by the traffic thread once per iteration. */
	atomic_int			report_requested;
	atomic_int			snapshot_ready;
	atomic_int			stop;

	/* Published before snapshot_ready, consumed after it is acquired. */
	uint64_t			snapshot_iters;
	cycles_t			snapshot_time;

	/* Traffic thread only, kept out of duration_param so the infinite path
	 * shares no mutable state with the duration machinery. */
	uint64_t			last_iters;
	cycles_t			interval_start;

	struct timespec			first_deadline;
	int				interval_secs;
	int				started;
	int				running;
};

static struct lat_report_ctx lat_report;

/* Closes the interval that just ended and opens the next one. Traffic thread. */
static void publish_lat_interval(struct lat_report_ctx *rep,
		struct perftest_parameters *user_param)
{
	cycles_t now = get_cycles();

	rep->snapshot_iters = user_param->iters - rep->last_iters;
	rep->snapshot_time = now - rep->interval_start;

	rep->last_iters = user_param->iters;
	rep->interval_start = now;

	/* Withdraw before publishing, so the reporter's next request cannot be
	 * mistaken for this one and dropped. */
	atomic_store_explicit(&rep->report_requested, 0, memory_order_relaxed);
	atomic_store_explicit(&rep->snapshot_ready, 1, memory_order_release);
}

static void *lat_report_thread(void *arg)
{
	struct lat_report_ctx *rep = (struct lat_report_ctx *)arg;
	struct perftest_parameters *user_param = rep->user_param;
	struct timespec deadline;

	/* Thread creation and the initial CPU sampling are setup, not latency, so
	 * the first interval starts from the baseline the traffic thread posts. */
	pthread_mutex_lock(&rep->lock);
	while (!rep->started &&
	       !atomic_load_explicit(&rep->stop, memory_order_acquire))
		pthread_cond_wait(&rep->wake, &rep->lock);
	deadline = rep->first_deadline;
	pthread_mutex_unlock(&rep->lock);

	while (!atomic_load_explicit(&rep->stop, memory_order_acquire)) {
		struct timespec now;
		uint64_t iters;
		cycles_t interval_time;

		clock_gettime(CLOCK_MONOTONIC, &now);
		if (deadline.tv_sec < now.tv_sec ||
		    (deadline.tv_sec == now.tv_sec && deadline.tv_nsec <= now.tv_nsec)) {
			/* A peer that stopped answering can hold a report back past
			 * its deadline. Restart the schedule rather than fire the
			 * backlog in a burst. The nanoseconds matter: comparing
			 * seconds alone would drop a row still ahead of us. */
			deadline = now;
			deadline.tv_sec += rep->interval_secs;
		}

		pthread_mutex_lock(&rep->lock);
		while (!atomic_load_explicit(&rep->stop, memory_order_acquire)) {
			int rc = pthread_cond_timedwait(&rep->wake, &rep->lock,
							&deadline);

			if (rc == ETIMEDOUT)
				break;

			/* A spurious wakeup returns 0 and waits again. Anything else
			 * would spin on the same deadline, so stop reporting rather
			 * than print rows at an unintended rate. */
			if (rc) {
				fprintf(stderr, "Report thread wait failed: %s\n",
					strerror(rc));
				atomic_store_explicit(&rep->stop, 1, memory_order_release);
				break;
			}
		}
		pthread_mutex_unlock(&rep->lock);

		if (atomic_load_explicit(&rep->stop, memory_order_acquire))
			break;

		/* The traffic thread answers at its next iteration boundary, so the
		 * counters are never read while they are being updated. */
		atomic_store_explicit(&rep->report_requested, 1, memory_order_release);

		while (!atomic_load_explicit(&rep->snapshot_ready, memory_order_acquire)) {
			/* No row while stopping, or while a silent peer keeps the
			 * boundary out of reach. */
			if (atomic_load_explicit(&rep->stop, memory_order_acquire))
				return NULL;

			/* One ping-pong away in a healthy run; sleeping keeps the
			 * reporter off the traffic thread's back. */
			usleep(1000);
		}

		iters = rep->snapshot_iters;
		interval_time = rep->snapshot_time;

		atomic_store_explicit(&rep->snapshot_ready, 0, memory_order_relaxed);

		if (user_param->cpu_util_data.enable)
			get_cpu_stats(user_param, 2);

		print_report_lat_interval(user_param, iters, interval_time);

		if (user_param->cpu_util_data.enable)
			get_cpu_stats(user_param, 1);

		/* Absolute deadlines keep the cadence from drifting by the time
		 * each report took. */
		deadline.tv_sec += rep->interval_secs;
	}

	return NULL;
}

/* An infinite run has no margin to settle in and no end state to reach: it
 * counts every iteration from the first, and the reporter decides when a row
 * is printed. */
static int init_lat_infinitely(struct perftest_parameters *user_param)
{
	struct lat_report_ctx *rep = &lat_report;
	pthread_condattr_t cond_attr;

	sigint_flag = 0;

	/* The interval baseline lives in the report context, so
	 * user_param->last_iters stays a BW-only field. */
	user_param->iters = 0;

	signal(SIGINT, handle_sigint);

	memset(rep, 0, sizeof(*rep));
	rep->user_param = user_param;
	rep->interval_secs = user_param->duration;
	atomic_init(&rep->report_requested, 0);
	atomic_init(&rep->snapshot_ready, 0);
	atomic_init(&rep->stop, 0);

	if (pthread_mutex_init(&rep->lock, NULL)) {
		fprintf(stderr, "Couldn't initialize the report thread mutex\n");
		return FAILURE;
	}

	if (pthread_condattr_init(&cond_attr)) {
		fprintf(stderr, "Couldn't initialize the report thread cond attr\n");
		pthread_mutex_destroy(&rep->lock);
		return FAILURE;
	}

	/* Deadlines come from CLOCK_MONOTONIC; a cond left on the realtime clock
	 * would read them as long past and fire every report immediately. */
	if (pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC)) {
		fprintf(stderr, "Couldn't set the report thread cond clock\n");
		pthread_condattr_destroy(&cond_attr);
		pthread_mutex_destroy(&rep->lock);
		return FAILURE;
	}

	if (pthread_cond_init(&rep->wake, &cond_attr)) {
		fprintf(stderr, "Couldn't initialize the report thread cond\n");
		pthread_condattr_destroy(&cond_attr);
		pthread_mutex_destroy(&rep->lock);
		return FAILURE;
	}

	pthread_condattr_destroy(&cond_attr);

	if (pthread_create(&rep->thread, NULL, lat_report_thread, rep)) {
		fprintf(stderr, "Couldn't create the report thread\n");
		pthread_cond_destroy(&rep->wake);
		pthread_mutex_destroy(&rep->lock);
		return FAILURE;
	}

	rep->running = 1;

	if (user_param->cpu_util_data.enable)
		get_cpu_stats(user_param, 1);

	pthread_mutex_lock(&rep->lock);
	clock_gettime(CLOCK_MONOTONIC, &rep->first_deadline);
	rep->first_deadline.tv_sec += rep->interval_secs;
	rep->interval_start = get_cycles();
	rep->started = 1;
	pthread_cond_signal(&rep->wake);
	pthread_mutex_unlock(&rep->lock);

	return SUCCESS;
}

/* Stops the reporter. The notice is for a clean stop only: an error path has
 * already said what went wrong. */
static void stop_lat_infinitely(int stopped_by_user)
{
	struct lat_report_ctx *rep = &lat_report;

	if (rep->running) {
		pthread_mutex_lock(&rep->lock);
		atomic_store_explicit(&rep->stop, 1, memory_order_release);
		pthread_cond_signal(&rep->wake);
		pthread_mutex_unlock(&rep->lock);

		pthread_join(rep->thread, NULL);

		pthread_cond_destroy(&rep->wake);
		pthread_mutex_destroy(&rep->lock);
		rep->running = 0;
	}

	if (stopped_by_user)
		printf("\n User stopped traffic\n");
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_lat_write_infinitely(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t                scnt = 0;
	uint64_t                rcnt = 0;
	int                     ne = 0;
	int			err = 0;
	int			return_value = 0;
	int 			poll_buf_offset = 0;
	volatile char           *poll_buf = NULL;
	volatile char           *post_buf = NULL;

	struct ibv_wc           wc;

	int 			cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
	cycles_t 		total_gap_cycles = (cycles_t)user_param->latency_gap * cpu_mhz;
	cycles_t 		end_cycle;

	prepare_lat_send_wr(ctx, user_param);

	if((user_param->use_xrc || user_param->connection_type == DC))
		poll_buf_offset = 1;

	post_buf = (char*)ctx->buf[0] + user_param->size - 1;
	poll_buf = (char*)ctx->buf[0] + (user_param->num_of_qps + poll_buf_offset)*BUFF_SIZE(ctx->size, ctx->cycle_buffer) + user_param->size - 1;

	if (init_lat_infinitely(user_param))
		return FAILURE;

	/* Done with setup. Start the test. */
	while (!sigint_flag) {

		if (atomic_load_explicit(&lat_report.report_requested, memory_order_relaxed)) {
			/* Pairs with the reporter's release of the request, ordering
			 * its read of the last snapshot before this overwrite. Only
			 * once per interval, so the loop keeps its relaxed load. */
			atomic_thread_fence(memory_order_acquire);
			publish_lat_interval(&lat_report, user_param);
		}

		/* The server sends first, so it has nothing to wait for on its
		 * first pass. */
		if (!(scnt < 1 && user_param->machine == SERVER)) {
			rcnt++;

			/* The peer may never answer, so the wait gives up on SIGINT.
			 * This costs nothing the duration loop does not already pay:
			 * it reads user_param->state here for the same reason. */
			while (*poll_buf != (char)rcnt && !sigint_flag);
			if (sigint_flag)
				break;
		}

		if (user_param->latency_gap) {
			end_cycle = get_cycles() + total_gap_cycles;
			while (get_cycles() < end_cycle) {
				continue;
			}
		}

		/* The payload's last byte carries the sequence number the peer
		 * polls on, so stamp it before posting the send. */
		*post_buf = (char)++scnt;

		err = post_send_method(ctx, 0, user_param);

		if (err) {
			fprintf(stderr,"Couldn't post send: scnt=%lu\n",scnt);
			return_value = 1;
			break;
		}

		do { ne = ibv_poll_cq(ctx->send_cq, 1, &wc); } while (ne == 0 && !sigint_flag);
		if (sigint_flag)
			break;

		if(ne > 0) {

			if (wc.status != IBV_WC_SUCCESS) {
				//coverity[uninit_use_in_call]
				NOTIFY_COMP_ERROR_SEND(wc,scnt,user_param->iters);
				return_value = 1;
				break;
			}

			user_param->iters++;

		} else if (ne < 0) {
			fprintf(stderr, "poll CQ failed %d\n", ne);
			return_value = FAILURE;
			break;
		}
	}

	stop_lat_infinitely(return_value == 0);

	return return_value;
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_lat_write_imm_infinitely(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t                scnt = 0;
	uint64_t                rcnt = 0;
	int                     ne = 0;
	int			err = 0;
	int			return_value = 0;

	struct ibv_wc           wc;
	struct ibv_recv_wr 	*bad_wr_recv = NULL;

	int 			cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
	cycles_t 		total_gap_cycles = (cycles_t)user_param->latency_gap * cpu_mhz;
	cycles_t 		end_cycle;

	prepare_lat_send_wr(ctx, user_param);

	if (init_lat_infinitely(user_param))
		return FAILURE;

	/* Done with setup. Start the test. */
	while (!sigint_flag) {

		if (atomic_load_explicit(&lat_report.report_requested, memory_order_relaxed)) {
			/* Pairs with the reporter's release of the request, ordering
			 * its read of the last snapshot before this overwrite. Only
			 * once per interval, so the loop keeps its relaxed load. */
			atomic_thread_fence(memory_order_acquire);
			publish_lat_interval(&lat_report, user_param);
		}

		/* The server sends first, so it has nothing to wait for on its
		 * first pass. */
		if (!(scnt < 1 && user_param->machine == SERVER)) {
			rcnt++;

			/* The peer may never answer, so the poll gives up on SIGINT. */
			do { ne = ibv_poll_cq(ctx->recv_cq, 1, &wc); } while (ne == 0 && !sigint_flag);
			if (sigint_flag)
				break;

			if (ne > 0) {
				if (wc.status != IBV_WC_SUCCESS) {
					//coverity[uninit_use_in_call]
					NOTIFY_COMP_ERROR_SEND(wc,scnt,user_param->iters);
					return_value = FAILURE;
					break;
				}

				if (!(wc.wc_flags & IBV_WC_WITH_IMM)) {
					//coverity[uninit_use_in_call]
					NOTIFY_COMP_FLAGS_MISMATCH_SEND(wc, IBV_WC_WITH_IMM, scnt, rcnt);
					return_value = FAILURE;
					break;
				}

				/* No iteration count to run the receive depth out
				 * against, so every consumed WQE is posted back. */
				if (!user_param->use_unsolicited_write) {
					if (user_param->use_srq) {
						if (ibv_post_srq_recv(ctx->srq, &ctx->rwr[get_wr_index(wc.wr_id)], &bad_wr_recv)) {
							fprintf(stderr, "Couldn't post recv SRQ. QP = %d: counter=%lu\n",(int)wc.qp_num, rcnt);
							return_value = 1;
							break;
						}
					} else {
						if (ibv_post_recv(ctx->qp[get_wr_id_qp_index(wc.wr_id)], &ctx->rwr[get_wr_index(wc.wr_id)], &bad_wr_recv)) {
							fprintf(stderr, "Couldn't post recv: rcnt=%lu\n", rcnt);
							return_value = 15;
							break;
						}
					}
				}
			} else if (ne < 0) {
				fprintf(stderr, "poll CQ failed %d\n", ne);
				return_value = FAILURE;
				break;
			}
		}

		if (user_param->latency_gap) {
			end_cycle = get_cycles() + total_gap_cycles;
			while (get_cycles() < end_cycle) {
				continue;
			}
		}

		++scnt;
		err = post_send_method(ctx, 0, user_param);

		if (err) {
			fprintf(stderr,"Couldn't post send: scnt=%lu\n",scnt);
			return_value = 1;
			break;
		}

		do { ne = ibv_poll_cq(ctx->send_cq, 1, &wc); } while (ne == 0 && !sigint_flag);
		if (sigint_flag)
			break;

		if(ne > 0) {

			if (wc.status != IBV_WC_SUCCESS) {
				//coverity[uninit_use_in_call]
				NOTIFY_COMP_ERROR_SEND(wc,scnt,user_param->iters);
				return_value = 1;
				break;
			}

			user_param->iters++;

		} else if (ne < 0) {
			fprintf(stderr, "poll CQ failed %d\n", ne);
			return_value = FAILURE;
			break;
		}
	}

	stop_lat_infinitely(return_value == 0);

	return return_value;
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_lat(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t	scnt = 0;
	int 		ne;
	int		err = 0;
	struct 		ibv_wc wc;
	int 		cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
	int 		total_gap_cycles = user_param->latency_gap * cpu_mhz;
	cycles_t 	end_cycle, start_gap;

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	ctx->wr[0].sg_list->length = user_param->size;
	ctx->wr[0].send_flags = IBV_SEND_SIGNALED;

	if (user_param->test_type == DURATION)
		init_lat_duration(user_param);

	while (scnt < user_param->iters || (user_param->test_type == DURATION && user_param->state != END_STATE)) {
		if (user_param->latency_gap) {
			start_gap = get_cycles();
			end_cycle = start_gap + total_gap_cycles;
			while (get_cycles() < end_cycle) {
				continue;
			}
		}
		if (user_param->test_type == ITERATIONS)
			user_param->tposted[scnt++] = get_cycles();

		err = post_send_method(ctx, 0, user_param);

		if (err) {
			fprintf(stderr,"Couldn't post send: scnt=%lu\n",scnt);
			return 1;
		}

		if (user_param->test_type == DURATION && user_param->state == END_STATE)
			break;

		if (user_param->use_event) {
			if (ctx_notify_events(ctx->send_channel)) {
				fprintf(stderr, "Couldn't request CQ notification\n");
				return 1;
			}
		}

		do {
			ne = ibv_poll_cq(ctx->send_cq, 1, &wc);
			if(ne > 0) {
				if (wc.status != IBV_WC_SUCCESS) {
					//coverity[uninit_use_in_call]
					NOTIFY_COMP_ERROR_SEND(wc,scnt,scnt);
					return 1;
				}
				if (user_param->test_type==DURATION && user_param->state == SAMPLE_STATE)
					user_param->iters++;

			} else if (ne < 0) {
				fprintf(stderr, "poll CQ failed %d\n", ne);
				return FAILURE;
			}

		} while (!user_param->use_event && ne == 0);
	}

	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
int run_iter_lat_send(struct pingpong_context *ctx,struct perftest_parameters *user_param)
{
	uint64_t		scnt = 0; /* sent packets counter */
	uint64_t		rcnt = 0; /* received packets counter */
	int			poll = 0;
	int			ne;
	int			err = 0;
	struct ibv_wc		wc;
	struct ibv_recv_wr	*bad_wr_recv;

	int  			firstRx = 1;
	int 			size_per_qp = (user_param->use_srq) ?
					user_param->rx_depth/user_param->num_of_qps : user_param->rx_depth;
	int 			cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
	int			total_gap_cycles = user_param->latency_gap * cpu_mhz;
	int			send_flows_index = 0;
	int			recv_flows_index = 0;
	cycles_t 		end_cycle, start_gap;
	uintptr_t		primary_send_addr = ctx->sge_list[0].addr;
	uintptr_t		primary_recv_addr = ctx->recv_sge_list[0].addr;
	bool			with_imm_data = false;
	bool			verify_imm_data = false;
	uint32_t		expected_imm_data = htobe32(DEF_IMM);

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	if (user_param->verb == SEND_IMM) {
		with_imm_data = true;
		verify_imm_data = IMM_DATA_VERIFIABLE(user_param);
	}

	if (user_param->connection_type != RawEth) {
		ctx->wr[0].sg_list->length = user_param->size;
		ctx->wr[0].send_flags = 0;
	}
	if (user_param->size <= user_param->inline_size) {
		ctx->wr[0].send_flags |= IBV_SEND_INLINE;
	}
	while (scnt < user_param->iters || rcnt < user_param->iters ||
			( (user_param->test_type == DURATION && user_param->state != END_STATE))) {

		/*
		 * Get the received packet. make sure that the client won't enter here until he sends
		 * his first packet (scnt < 1)
		 * server will enter here first and wait for a packet to arrive (from the client)
		 */
		if ((rcnt < user_param->iters || user_param->test_type == DURATION) && !(scnt < 1 && user_param->machine == CLIENT)) {
			if (user_param->use_event) {
				if (ctx_notify_events(ctx->recv_channel)) {
					fprintf(stderr , " Failed to notify events to CQ\n");
					return 1;
				}
			}
			do {
				ne = ibv_poll_cq(ctx->recv_cq,1,&wc);
				if (user_param->test_type == DURATION && user_param->state == END_STATE)
					break;

				if (ne > 0) {
					if (firstRx) {
						set_on_first_rx_packet(user_param);
						firstRx = 0;
					}

					if (wc.status != IBV_WC_SUCCESS) {
						//coverity[uninit_use_in_call]
						NOTIFY_COMP_ERROR_RECV(wc,rcnt);
						return FAILURE;
					}

					if (with_imm_data) {
						if (!(wc.wc_flags & IBV_WC_WITH_IMM)) {
							//coverity[uninit_use_in_call]
							NOTIFY_COMP_FLAGS_MISMATCH_RECV(wc, IBV_WC_WITH_IMM, rcnt);
							return FAILURE;
						}

						if (verify_imm_data && wc.imm_data != expected_imm_data) {
							NOTIFY_COMP_IMM_MISMATCH_RECV(wc, expected_imm_data, rcnt);
							return FAILURE;
						}
					}

					rcnt++;

					if (user_param->test_type == DURATION && user_param->state == SAMPLE_STATE)
						user_param->iters++;

					/*if we're in duration mode or there
					 * is enough space in the rx_depth,
					 * post that you received a packet.
					 */
					if (user_param->test_type == DURATION || (rcnt + size_per_qp <= user_param->iters)) {
						if (user_param->use_srq) {
							if (ibv_post_srq_recv(ctx->srq, &ctx->rwr[get_wr_index(wc.wr_id)], &bad_wr_recv)) {
								fprintf(stderr, "Couldn't post recv SRQ. QP = %d: counter=%lu\n",(int)wc.qp_num, rcnt);
								return 1;
							}

						} else {
							if (ibv_post_recv(ctx->qp[get_wr_id_qp_index(wc.wr_id)], &ctx->rwr[get_wr_index(wc.wr_id)], &bad_wr_recv)) {
								fprintf(stderr, "Couldn't post recv: rcnt=%lu\n", rcnt);
								return 15;
							}
						}
						if (user_param->flows != DEF_FLOWS) {
							if (++recv_flows_index == user_param->flows) {
								recv_flows_index = 0;
								ctx->recv_sge_list[0].addr = primary_recv_addr;
							} else {
								ctx->recv_sge_list[0].addr += INC(user_param->size, ctx->cache_line_size);
							}
						}
					}
				} else if (ne < 0) {
					fprintf(stderr, "poll CQ failed %d\n", ne);
					return 1;
				}
			} while (!user_param->use_event && ne == 0);
		}

		if (scnt < user_param->iters || (user_param->test_type == DURATION && user_param->state != END_STATE)) {

			if (user_param->latency_gap) {
				start_gap = get_cycles();
				end_cycle = start_gap + total_gap_cycles;
				while (get_cycles() < end_cycle) {
					continue;
				}
			}

			if (user_param->test_type == ITERATIONS)
				user_param->tposted[scnt] = get_cycles();

			scnt++;

			if (scnt % user_param->cq_mod == 0 || (user_param->test_type == ITERATIONS && scnt == user_param->iters)) {
				poll = 1;
				ctx->wr[0].send_flags |= IBV_SEND_SIGNALED;
			}

			/* if we're in duration mode and the time is over, exit from this function */
			if (user_param->test_type == DURATION && user_param->state == END_STATE)
				break;

			/* send the packet that's in index 0 on the buffer */
			err = post_send_method(ctx, 0, user_param);

			if (err) {
				fprintf(stderr,"Couldn't post send: scnt=%lu \n",scnt);
				return 1;
			}
			if (user_param->flows != DEF_FLOWS) {
				if (++send_flows_index == user_param->flows) {
					send_flows_index = 0;
					ctx->sge_list[0].addr = primary_send_addr;
				} else {
					ctx->sge_list[0].addr = primary_send_addr + (ctx->flow_buff_size * send_flows_index);
				}
			}
			if (poll == 1) {

				struct ibv_wc s_wc;
				int s_ne;

				if (user_param->use_event) {
					if (ctx_notify_events(ctx->send_channel)) {
						fprintf(stderr , " Failed to notify events to CQ");
						return FAILURE;
					}
				}

				/* wait until you get a cq for the last packet */
				do {
					s_ne = ibv_poll_cq(ctx->send_cq, 1, &s_wc);
				} while (!user_param->use_event && s_ne == 0);

				if (s_ne < 0) {
					fprintf(stderr, "poll on Send CQ failed %d\n", s_ne);
					return FAILURE;
				}

				if (s_wc.status != IBV_WC_SUCCESS) {
					//coverity[uninit_use_in_call]
					NOTIFY_COMP_ERROR_SEND(s_wc,scnt,scnt)
						return 1;
				}
				poll = 0;
				ctx->wr[0].send_flags &= ~IBV_SEND_SIGNALED;
			}
		}
	}

	return 0;
}
/******************************************************************************
 *Server
 ******************************************************************************/
int run_iter_lat_burst_server(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	int i;
	int ne;
	int err;
	uint64_t scnt = 0;
	uint64_t rcnt = 0;
	uint64_t ccnt = 0;
	struct ibv_wc		*wc = NULL;
	struct ibv_send_wr	*bad_wr;
	struct ibv_recv_wr      *bad_wr_recv = NULL;
	int qp_index;
	bool				with_imm_data = false;
	bool				verify_imm_data = false;
	uint32_t			expected_imm_data = htobe32(DEF_IMM);

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	if (user_param->verb == SEND_IMM || user_param->verb == WRITE_IMM) {
		with_imm_data = true;
		verify_imm_data = IMM_DATA_VERIFIABLE(user_param);
	}

	ALLOCATE(wc, struct ibv_wc, user_param->burst_size);

	/* main loop for polling */
	while (rcnt < user_param->iters) {

		ne = ibv_poll_cq(ctx->recv_cq, user_param->burst_size, wc);
		if (ne > 0) {
			for (i = 0; i < ne; i++) {
				qp_index = (int)get_wr_id_qp_index(wc[i].wr_id);
				if (wc[i].status != IBV_WC_SUCCESS) {
					NOTIFY_COMP_ERROR_RECV(wc[i], rcnt);
					free(wc);
					return FAILURE;
				}

				if (with_imm_data) {
					if (!(wc[i].wc_flags & IBV_WC_WITH_IMM)) {
						NOTIFY_COMP_FLAGS_MISMATCH_RECV(wc[i], IBV_WC_WITH_IMM, rcnt);
						free(wc);
						return FAILURE;
					}

					if (verify_imm_data && wc[i].imm_data != expected_imm_data) {
						NOTIFY_COMP_IMM_MISMATCH_RECV(wc[i], expected_imm_data, rcnt);
						free(wc);
						return FAILURE;
					}
				}

				rcnt++;
				if (rcnt%user_param->reply_every == 0 && scnt - ccnt < user_param->tx_depth) {
					err = ibv_post_send(ctx->qp[0], &ctx->wr[0], &bad_wr);
					if (err) {
						fprintf(stderr, "Couldn't post send: scnt=%lu\n", scnt);
						free(wc);
						return FAILURE;
					}
					scnt++;
				}

				if (ibv_post_recv(ctx->qp[qp_index], &ctx->rwr[qp_index], &bad_wr_recv)) {
					fprintf(stderr, "Couldn't post recv Qp=%d rcnt=%lu\n", (int)wc[i].qp_num, rcnt);
					free(wc);
					return FAILURE;
				}
			}
		} else if (ne < 0) {
			fprintf(stderr, "poll CQ failed %d\n", ne);
			free(wc);
			return FAILURE;
		}
		ne = ibv_poll_cq(ctx->send_cq, CTX_POLL_BATCH, wc);
		if (ne > 0) {
			for (i = 0; i < ne; i++) {
				if (wc[i].status != IBV_WC_SUCCESS) {
					NOTIFY_COMP_ERROR_SEND(wc[i], scnt, ccnt);
					free(wc);
					return FAILURE;
				}
				ccnt++;
			}

		} else if (ne < 0) {
			fprintf(stderr, "poll CQ failed %d\n", ne);
			free(wc);
			return FAILURE;
		}
	}
	free(wc);
	return SUCCESS;
}
/******************************************************************************
 *Client
 ******************************************************************************/
int run_iter_lat_burst(struct pingpong_context *ctx, struct perftest_parameters *user_param)
{
	uint64_t		totscnt = 0; /* sent packets counter */
	uint64_t		totccnt = 0; /* complete sent packets counter */
	uint64_t		totrcnt = 0; /* received packets counter */
	uint64_t	   	tot_iters;
	uint64_t		pong_cnt = 0; /* counts how many pongs arrived */
	int			ne, ns;
	int			err = 0;
	int			i = 0;
	int			qp_index;
	struct ibv_wc		*wc;
	struct ibv_send_wr	*bad_wr;
	int			cpu_mhz;
	int			return_value = 0;
	/* Rate Limiter*/
	int			rate_limit_pps = 0;
	double			gap_time = 0;   /* in usec */
	cycles_t		gap_cycles = 0; /* in cycles */
	cycles_t		gap_deadline = 0;
	unsigned int		number_of_bursts = 0;
	int			burst_iter = 0;
	int			is_sending_burst = 0;
	struct ibv_recv_wr      *bad_wr_recv = NULL;
	bool		with_imm_data = false;
	bool		verify_imm_data = false;
	uint32_t	expected_imm_data = htobe32(DEF_IMM);

	#ifdef HAVE_IBV_WR_API
	if (user_param->connection_type != RawEth)
		ctx_post_send_work_request_func_pointer(ctx, user_param);
	#endif

	if (user_param->verb == SEND_IMM || user_param->verb == WRITE_IMM) {
		with_imm_data = true;
		verify_imm_data = IMM_DATA_VERIFIABLE(user_param);
	}

	ALLOCATE(wc, struct ibv_wc, user_param->burst_size);

	tot_iters = (uint64_t)user_param->iters;

	/* If using rate limiter, calculate gap time between bursts */
	cpu_mhz = get_cpu_mhz(user_param->cpu_freq_f);
	if (cpu_mhz <= 0) {
		fprintf(stderr, "Failed: couldn't acquire cpu frequency for rate limiter.\n");
		return_value = FAILURE;
		goto cleaning;
	}
	if (user_param->rate_limit > 0 ) {
		if (user_param->rate_limit_type == SW_RATE_LIMIT) {
			switch (user_param->rate_units) {
				case MEGA_BYTE_PS:
					rate_limit_pps = ((double)(user_param->rate_limit) / user_param->size) * 1048576;
					break;
				case GIGA_BIT_PS:
					rate_limit_pps = ((double)(user_param->rate_limit) / (user_param->size * 8)) * 1000000000;
					break;
				case PACKET_PS:
					rate_limit_pps = user_param->rate_limit;
					break;
				default:
					fprintf(stderr, " Failed: Unknown rate limit units\n");
					return_value = FAILURE;
					goto cleaning;
			}
			number_of_bursts = rate_limit_pps / user_param->burst_size;
			gap_time = 1000000 * (1.0 / number_of_bursts);
		}
	}

	gap_cycles = cpu_mhz * gap_time;

	/* main loop for posting */
	while (totrcnt < (totscnt / user_param->reply_every) || totccnt < tot_iters) {

		if (is_sending_burst == 0) {
			if (gap_deadline > get_cycles() && user_param->rate_limit_type == SW_RATE_LIMIT) {
				/* Go right to cq polling until gap time is over. */
				goto polling;
			}
			gap_deadline = get_cycles() + gap_cycles;
			is_sending_burst = 1;
			burst_iter = 0;
		}
		while ((totscnt < user_param->iters)
			&& (totscnt - totccnt) < (user_param->tx_depth) && !(is_sending_burst == 0 )) {

			err = ibv_post_send(ctx->qp[0],&ctx->wr[0],&bad_wr);

			if (err) {
				fprintf(stderr, "Couldn't post send: scnt=%lu\n", totscnt);
				free(wc);
				return FAILURE;
			}
			if (user_param->post_list == 1 && user_param->size <= (ctx->cycle_buffer / 2)) {
				increase_loc_addr(ctx->wr[0].sg_list, user_param->size, totscnt,
					ctx->my_addr[0], 0, ctx->cache_line_size, ctx->cycle_buffer);
			}
			totscnt += user_param->post_list;
			if (totscnt % user_param->reply_every == 0 && totscnt != 0) {
				user_param->tposted[pong_cnt] = get_cycles();
				pong_cnt++;
			}
			if (++burst_iter == user_param->burst_size) {
				is_sending_burst = 0;
			}
		}
polling:
		do {
			ne = ibv_poll_cq(ctx->recv_cq, CTX_POLL_BATCH, wc);
			if (ne > 0) {
				for (i = 0; i < ne; i++) {
					qp_index = (int)get_wr_id_qp_index(wc[i].wr_id);
					user_param->tcompleted[totrcnt] = get_cycles();
					totrcnt++;
					if (wc[i].status != IBV_WC_SUCCESS) {
						NOTIFY_COMP_ERROR_SEND(wc[i], totscnt, totccnt);
						return_value = FAILURE;
						goto cleaning;
					}

					if (with_imm_data) {
						if (!(wc[i].wc_flags & IBV_WC_WITH_IMM)) {
							NOTIFY_COMP_FLAGS_MISMATCH_SEND(wc[i], IBV_WC_WITH_IMM, totscnt, totccnt);
							return_value = FAILURE;
							goto cleaning;
						}

						if (verify_imm_data && wc[i].imm_data != expected_imm_data) {
							NOTIFY_COMP_IMM_MISMATCH_RECV(wc[i], expected_imm_data, totrcnt);
							return_value = FAILURE;
							goto cleaning;
						}
					}

					if (ibv_post_recv(ctx->qp[qp_index], &ctx->rwr[qp_index], &bad_wr_recv)) {
						fprintf(stderr, "Couldn't post recv Qp=%d rcnt=%lu\n", (int)wc[i].qp_num, totrcnt);
						return_value = FAILURE;
						goto cleaning;
					}
				}
			} else if (ne < 0) {
				fprintf(stderr, "poll CQ failed %d\n", ne);
				return_value = 1;
				goto cleaning;
			}
			ns = ibv_poll_cq(ctx->send_cq, user_param->burst_size, wc);
			if (ns > 0) {
				for (i = 0; i < ns; i++) {
					if (wc[i].status != IBV_WC_SUCCESS) {
						NOTIFY_COMP_ERROR_SEND(wc[i], totscnt, totccnt);
						return_value = FAILURE ;
						goto cleaning;
					}
					totccnt += user_param->cq_mod;
				}
			} else if (ns < 0) {
				fprintf(stderr, "poll CQ failed %d\n", ne);
				return_value = 1;
				goto cleaning;
			}
		} while (ne != 0);
	}
	free(wc);
	return SUCCESS;
cleaning:
	free(wc);
	return return_value;
}
/******************************************************************************
 *
 ******************************************************************************/
uint16_t ctx_get_local_lid(struct ibv_context *context,int port)
{
	struct ibv_port_attr attr;

	if (ibv_query_port(context,port,&attr))
		return 0;

	//coverity[uninit_use]
	return attr.lid;
}

/******************************************************************************
 *
 ******************************************************************************/
void catch_alarm(int sig)
{
	switch (duration_param->state) {
		case START_STATE:
			duration_param->state = SAMPLE_STATE;
			get_cpu_stats(duration_param,1);
			duration_param->tposted[0] = get_cycles();
			alarm(duration_param->duration - 2*(duration_param->margin));
			break;
		case SAMPLE_STATE:
			duration_param->state = STOP_SAMPLE_STATE;
			duration_param->tcompleted[0] = get_cycles();
			get_cpu_stats(duration_param,2);
			if (duration_param->margin > 0)
				alarm(duration_param->margin);
			else
				catch_alarm(0);

			break;
		case STOP_SAMPLE_STATE:
			duration_param->state = END_STATE;
			break;
		default:
			fprintf(stderr,"unknown state\n");
	}
}

void check_alive(int sig)
{
	if (check_alive_data.current_totrcnt > check_alive_data.last_totrcnt) {
		check_alive_data.last_totrcnt = check_alive_data.current_totrcnt;
		alarm(60);
	} else if (check_alive_data.current_totrcnt == check_alive_data.last_totrcnt && check_alive_data.current_totrcnt < check_alive_data.g_total_iters) {
		fprintf(stderr," Did not get Message for 120 Seconds, exiting..\n Total Received=%d, Total Iters Required=%d\n",check_alive_data.current_totrcnt, check_alive_data.g_total_iters);

		if (check_alive_data.is_events) {
			/* Can't report BW, as we are stuck in event_loop */
			fprintf(stderr," Due to this issue, Perftest cannot produce a report when in event mode.\n");
			exit(FAILURE);
		}
		else {
			/* exit nice from run_iter function and report known bw/mr */
			check_alive_data.to_exit = 1;
		}
	}
}

/******************************************************************************
 *
 ******************************************************************************/
void print_bw_infinite_mode()
{
	print_report_bw(duration_param,NULL);
	duration_param->last_iters = duration_param->iters;
	duration_param->tposted[0] = get_cycles();
}

/******************************************************************************
 *
 ******************************************************************************/
void *handle_signal_print_thread(void* duration)
{
	int* duration_p = (int*) duration;
	while(1){
		sleep(*duration_p);
		print_bw_infinite_mode();
	}

}

/******************************************************************************
 *
 ******************************************************************************/
#ifdef HAVE_PACKET_PACING
int check_packet_pacing_support(struct pingpong_context *ctx)
{
	struct ibv_device_attr_ex attr;
	memset(&attr, 0, sizeof (struct ibv_device_attr_ex));

	if (ibv_query_device_ex(ctx->context, NULL, &attr)) {
		fprintf(stderr, "ibv_query_device_ex failed\n");
		return FAILURE;
	}

	/* qp_rate_limit_max > 0 if PP is supported */
	return attr.packet_pacing_caps.qp_rate_limit_max > 0 ? SUCCESS : FAILURE;
}
#endif

int run_iter_fs(struct pingpong_context *ctx, struct perftest_parameters *user_param) {

	struct raw_ethernet_info	*my_dest_info = NULL;
	struct raw_ethernet_info	*rem_dest_info = NULL;

	struct ibv_flow			**flow_create_result;
	struct ibv_flow_attr		**flow_rules;
	int 				flow_index = 0;
	int				qp_index = 0;
	int				retval = SUCCESS;
	uint64_t			tot_fs_cnt    = 0;
	uint64_t			allocated_flows = 0;
	uint64_t			tot_iters = 0;

	/* Allocate user input dependable structs */
	ALLOCATE(my_dest_info, struct raw_ethernet_info, user_param->num_of_qps);
	memset(my_dest_info, 0, sizeof(struct raw_ethernet_info) * user_param->num_of_qps);
	ALLOCATE(rem_dest_info, struct raw_ethernet_info, user_param->num_of_qps);
	memset(rem_dest_info, 0, sizeof(struct raw_ethernet_info) * user_param->num_of_qps);

	if (user_param->test_type == ITERATIONS) {
		user_param->flows = user_param->iters * user_param->num_of_qps;
		allocated_flows = user_param->iters;
	} else if (user_param->test_type == DURATION) {
		allocated_flows = (2 * MAX_FS_PORT) - (user_param->server_port + user_param->client_port);
	}


	ALLOCATE(flow_create_result, struct ibv_flow*, allocated_flows * user_param->num_of_qps);
	ALLOCATE(flow_rules, struct ibv_flow_attr*, allocated_flows * user_param->num_of_qps);

	if(user_param->test_type == DURATION) {
		duration_param = user_param;
		user_param->iters = 0;
		duration_param->state = START_STATE;
		signal(SIGALRM, catch_alarm);
		alarm(user_param->margin);
		if (user_param->margin > 0)
			alarm(user_param->margin);
		else
			catch_alarm(0); /* move to next state */
	}
	if (set_up_fs_rules(flow_rules, ctx, user_param, allocated_flows)) {
			fprintf(stderr, "Unable to set up flow rules\n");
			retval = FAILURE;
			goto cleaning;
	}

	do {/* This loop runs once in Iteration mode */
		for (qp_index = 0; qp_index < user_param->num_of_qps; qp_index++) {

			for (flow_index = 0; flow_index < allocated_flows; flow_index++) {

				if (user_param->test_type == ITERATIONS)
					user_param->tposted[tot_fs_cnt] = get_cycles();
				else if (user_param->test_type == DURATION && duration_param->state == END_STATE)
					break;
				flow_create_result[flow_index] =
					ibv_create_flow(ctx->qp[qp_index], flow_rules[(qp_index * allocated_flows) + flow_index]);
				if (user_param->test_type == ITERATIONS)
					user_param->tcompleted[tot_fs_cnt] = get_cycles();
				if (!flow_create_result[flow_index]) {
					perror("error");
					fprintf(stderr, "Couldn't attach QP\n");
					retval = FAILURE;
					goto cleaning;
				}
				if (user_param->test_type == ITERATIONS ||
				   (user_param->test_type == DURATION && duration_param->state == SAMPLE_STATE))
					tot_fs_cnt++;
				tot_iters++;
			}
		}
	} while (user_param->test_type == DURATION && duration_param->state != END_STATE);

	if (user_param->test_type == DURATION && user_param->state == END_STATE)
		user_param->iters = tot_fs_cnt;

cleaning:
	/* destroy open flows */
	for (flow_index = 0; flow_index < tot_iters; flow_index++) {
		if (ibv_destroy_flow(flow_create_result[flow_index])) {
			perror("error");
			fprintf(stderr, "Couldn't destroy flow\n");
		}
	}
	free(flow_rules);
	free(flow_create_result);
	free(my_dest_info);
	free(rem_dest_info);

	return retval;
}


/******************************************************************************
*
******************************************************************************/
static int gid_is_v4mapped(const union ibv_gid *gid)
{
	return (gid->raw[10] == 0xff && gid->raw[11] == 0xff &&
		!gid->raw[0] && !gid->raw[1] && !gid->raw[2] &&
		!gid->raw[3] && !gid->raw[4] && !gid->raw[5] &&
		!gid->raw[6] && !gid->raw[7] && !gid->raw[8] &&
		!gid->raw[9]);
}

/******************************************************************************
*
******************************************************************************/
static int gid_to_sockaddr(const union ibv_gid *gid, int ai_family,
			   struct sockaddr **addr, socklen_t *len)
{
	if (ai_family == AF_INET && gid_is_v4mapped(gid)) {
		struct sockaddr_in *s4;

		/* Skip 0.0.0.0 */
		if (!gid->raw[12] && !gid->raw[13] &&
		    !gid->raw[14] && !gid->raw[15])
			return -1;

		s4 = (struct sockaddr_in *)calloc(1, sizeof(*s4));
		s4->sin_family = AF_INET;
		memcpy(&s4->sin_addr, &gid->raw[12], 4);
		*addr = (struct sockaddr *)s4;
		*len = sizeof(*s4);
		return 0;
	}

	if (ai_family == AF_INET6 && !gid_is_v4mapped(gid)) {
		struct sockaddr_in6 *s6;
		int j, all_zero = 1;

		for (j = 0; j < 16; j++) {
			if (gid->raw[j]) { all_zero = 0; break; }
		}
		if (all_zero)
			return -1;

		/* Skip link-local (fe80::/10) — not routable across subnets */
		if (gid->raw[0] == 0xfe && (gid->raw[1] & 0xc0) == 0x80)
			return -1;

		s6 = (struct sockaddr_in6 *)calloc(1, sizeof(*s6));
		s6->sin6_family = AF_INET6;
		memcpy(&s6->sin6_addr, gid->raw, 16);
		*addr = (struct sockaddr *)s6;
		*len = sizeof(*s6);
		return 0;
	}

	return -1;
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_allocate_nodes(struct pingpong_context *ctx,
	struct perftest_parameters *user_param, struct rdma_addrinfo *hints, bool retry)
{
	int rc = SUCCESS, i = 0;
	char error_message[ERROR_MSG_SIZE] = "";

	if (user_param->connection_type == UD
		|| user_param->connection_type == RawEth)
		hints->ai_port_space = RDMA_PS_UDP;
	else
		hints->ai_port_space = RDMA_PS_TCP;

	if(!retry){
		ALLOCATE(ctx->cma_master.nodes, struct cma_node, user_param->num_of_qps);
		if (!ctx->cma_master.nodes) {
			sprintf(error_message, "Failed to allocate memory for RDMA CM nodes.");
			goto error;
		}

		memset(ctx->cma_master.nodes, 0,
			(sizeof *ctx->cma_master.nodes) * user_param->num_of_qps);
	}


	for (i = 0; i < user_param->num_of_qps; i++) {
		if (ctx->cma_master.nodes[i].cma_id) {
			continue;
		}
		ctx->cma_master.nodes[i].id = i;
		if (user_param->machine == CLIENT) {
			rc = rdma_create_id(ctx->cma_master.channel,
				&ctx->cma_master.nodes[i].cma_id, NULL, hints->ai_port_space);
			if (rc) {
				sprintf(error_message, "Failed to create RDMA CM ID on cm_node %d.", i);
				goto error;
			}
		}
	}

	if (user_param->has_source_ip) {
		 if (retry && hints->ai_src_addr) {
			free(hints->ai_src_addr);
			hints->ai_src_addr = NULL;
		}
		if (AF_INET == user_param->ai_family) {
			struct sockaddr_in *source_addr;
			source_addr = calloc(1, sizeof(*source_addr));
			source_addr->sin_family = AF_INET;
			source_addr->sin_addr.s_addr = inet_addr(user_param->source_ip);

			if (source_addr->sin_addr.s_addr < 0) {
				fprintf(stderr, "Invalid source address.\n");
				return 1;
			}

			hints->ai_src_addr = (struct sockaddr *)(source_addr);
			hints->ai_src_len = sizeof(*source_addr);
		} else {
			int err = 0;
			struct sockaddr_in6 *source_addr;
			source_addr = calloc(1, sizeof(*source_addr));
			source_addr->sin6_family = AF_INET6;
			err = inet_pton(AF_INET6, user_param->source_ip, source_addr->sin6_addr.s6_addr);

			if (!err) {
				fprintf(stderr, "Invalid network address in the specified address family.\n");
				return 1;
			} else if (err < 0) {
				fprintf(stderr, "Invalid address family.\n");
				return 1;
			}

			hints->ai_src_addr = (struct sockaddr *)(source_addr);
			hints->ai_src_len = sizeof(*source_addr);
		}
	} else if (user_param->ib_devname) {
		/* No --bind_source_ip, but --ib-dev was specified.
		* rdma_cm ignores --ib-dev when resolving routes, so find an IP
		* on that device and pass it as the source address to bind the interface. */
		struct ibv_port_attr port_attr;
		union ibv_gid gid;

		if (!ibv_query_port(ctx->context, user_param->ib_port,
				    &port_attr)) {
			int idx;

			for (idx = 0; idx < port_attr.gid_tbl_len; idx++) {
				if (ibv_query_gid(ctx->context,
						  user_param->ib_port,
						  idx, &gid))
					continue;

				if (!gid_to_sockaddr(&gid,
						     user_param->ai_family,
						     &hints->ai_src_addr,
						     &hints->ai_src_len))
					break;
			}
		}
	}

	return rc;

error:
	while (--i >= 0) {
		rc = rdma_destroy_id(ctx->cma_master.nodes[i].cma_id);
		if (rc) {
			sprintf(error_message, "Failed to destroy RDMA CM ID for node %d.", i);
			break;
		}
	}

	if (!retry && ctx->cma_master.nodes) {
		free(ctx->cma_master.nodes);
		ctx->cma_master.nodes = NULL;
	}
	return error_handler(error_message);
}

/******************************************************************************
*
******************************************************************************/
void rdma_cm_destroy_qps(struct pingpong_context *ctx,
	struct perftest_parameters *user_param)
{
	int i;

	for (i = 0; i < user_param->num_of_qps; i++) {
		struct cma_node *cm_node = &ctx->cma_master.nodes[i];
		if (cm_node->cma_id && cm_node->cma_id->qp) {
			rdma_destroy_qp(cm_node->cma_id);
		}
		if (ctx->qp && ctx->qp[i]) {
			ctx->qp[i] = NULL;
		}
	}
}

/******************************************************************************
*
******************************************************************************/
int rdma_cm_destroy_cma(struct pingpong_context *ctx,
	struct perftest_parameters *user_param)
{
	int rc = SUCCESS, i;
	char error_message[ERROR_MSG_SIZE] = "";
	struct cma_node *cm_node;

	for (i = 0; i < user_param->num_of_qps; i++) {
		cm_node = &ctx->cma_master.nodes[i];
		if(cm_node && cm_node->cma_id)
		{
			if (cm_node->connected) {
				continue;
			}
			if (ctx->qp && ctx->qp[i]) {
				if (cm_node->cma_id->qp) {
					rdma_destroy_qp(cm_node->cma_id);
				} else {
					ibv_destroy_qp(ctx->qp[i]);
				}
				ctx->qp[i] = NULL;
			}
			if (user_param->ah_allocated && ctx->ah && ctx->ah[i]) {
				ibv_destroy_ah(ctx->ah[i]);
				ctx->ah[i] = NULL;
			}

			rc = rdma_destroy_id(cm_node->cma_id);
			if (rc) {
				sprintf(error_message,
					"Failed to destroy RDMA CM ID number %d.", i);
				return error_handler(error_message);
			}
			cm_node->cma_id = NULL;
		}
	}

	int connected_count = 0;
	for (i = 0; i < user_param->num_of_qps; i++) {
		if (ctx->cma_master.nodes[i].connected) {
			connected_count++;
		}
	}
	ctx->cma_master.connects_left = user_param->num_of_qps - connected_count;
	return rc;
}

int error_handler(char *error_message)
{
	fprintf(stderr, "%s\nERRNO: %s.\n", error_message, strerror(errno));
	return FAILURE;
}

/* --- Data Validation Helpers --- */

int data_validation_init(struct pingpong_context *ctx,
			 struct perftest_parameters *user_param)
{
	uint64_t markers_offset;
	uint32_t chunks_per_qp = user_param->validation_chunks_per_qp;

	if (!ctx->memory) {
		fprintf(stderr, "Data validation requested but no memory context available\n");
		return FAILURE;
	}

	if (!ctx->memory->validation_init) {
		fprintf(stderr, "Data validation requested but memory type does not support it\n");
		return FAILURE;
	}

	if (user_param->validation_mode == VALIDATION_MODE_READ)
		markers_offset = ctx->atomic_returns_offset;  /* F&A return values */
	else
		markers_offset = ctx->tail_markers_offset;    /* NIC-written atomics */

	{
		struct validation_config vcfg = {
			.buffer_base = ctx->buf[0],
			.buffer_size = ctx->buff_size,
			.markers_offset = markers_offset,
			.recv_slots_offset = ctx->recv_slots_offset,
			.payload_size = ctx->payload_size,
			.ops_per_chunk = user_param->validation_chunk_size,
			.num_qps = user_param->num_of_qps,
			.chunks_per_qp = chunks_per_qp,
			.validation_mode = user_param->validation_mode,
			.debug_enabled = user_param->data_validation_debug,
			.numa_node = host_validation_get_numa_node(user_param->ib_devname),
		};
		if (ctx->memory->validation_init(ctx->memory, &vcfg) != 0) {
			fprintf(stderr, "Failed to create validation context\n");
			return FAILURE;
		}
	}
	return SUCCESS;
}

int data_validation_start(struct pingpong_context *ctx,
			  struct perftest_parameters *user_param,
			  const char *role)
{
	if (!ctx->memory || !ctx->memory->validation_start) {
		fprintf(stderr, "Data validation: cannot start - not initialized\n");
		return FAILURE;
	}

	if (ctx->memory->validation_start(ctx->memory) != 0) {
		fprintf(stderr, "Failed to start validation kernel\n");
		return FAILURE;
	}
	return SUCCESS;
}

int data_validation_stop_and_report(struct pingpong_context *ctx,
				    struct perftest_parameters *user_param,
				    const char *role)
{
	struct data_validation_result result = {0};

	if (!ctx->memory || !ctx->memory->validation_stop) {
		fprintf(stderr, "VALIDATION: ERROR - not initialized\n");
		return FAILURE;
	}

	if (ctx->memory->validation_stop(ctx->memory, &result) != 0) {
		fprintf(stderr, "VALIDATION: ERROR - validation_stop() failed\n");
		return FAILURE;
	}

	/*
	 * Order matters here, and each branch was reached in testing by a
	 * different real condition.
	 *
	 * Errors first. A run whose chunks all mismatched has errors > 0 and
	 * bytes_validated == 0, and testing "nothing validated" ahead of it
	 * hides a genuine failure behind a message about missing data.
	 *
	 * Then nothing-validated. Backends set
	 * passed = (errors == 0 && chunks_validated > 0), so a run that
	 * observed no completed cycle also has passed == 0, and the !passed
	 * branch would claim a failure with every error field still at its
	 * initialised zero:
	 *
	 *   VALIDATION: FAILED - 0 error(s), first at QP 0, Chunk 0,
	 *                        Offset 0 (expected 0x00, got 0x00)
	 *
	 * which contradicts itself and hides the real condition.
	 * bytes_validated == 0 is that same condition counted differently: a
	 * chunk that mismatches at its very first byte contributes no compared
	 * bytes but still increments the chunk count.
	 *
	 * All three paths return FAILURE. Validating nothing is not a pass.
	 */
	if (result.errors_found > 0) {
		fprintf(stderr, "VALIDATION: FAILED%s%s%s - %lu error(s), "
			"first at QP %u, Chunk %u, Offset %lu "
			"(expected 0x%02x, got 0x%02x)\n",
			role ? " (" : "", role ? role : "", role ? ")" : "",
			(unsigned long)result.errors_found,
			result.error_qp_id, result.error_chunk_id,
			result.error_byte_offset,
			result.error_expected, result.error_actual);
		return FAILURE;
	}

	if (result.chunks_validated == 0 || result.bytes_validated == 0) {
		fprintf(stderr, "VALIDATION: WARNING%s%s%s - no data validated"
			" (%lu chunks, %lu bytes)\n",
			role ? " (" : "", role ? role : "", role ? ")" : "",
			(unsigned long)result.chunks_validated,
			(unsigned long)result.bytes_validated);
		return FAILURE;
	}

	/*
	 * Unreachable for the backends in tree, which derive passed from the
	 * two conditions above. Kept so a backend that fails for a reason it
	 * has not expressed as an error count still reports rather than
	 * silently passing -- and says so, instead of printing a zeroed error
	 * record that would read as corruption at offset 0.
	 */
	if (!result.passed) {
		fprintf(stderr, "VALIDATION: FAILED%s%s%s - backend reported "
			"failure with no error recorded (%lu chunks, %lu bytes)\n",
			role ? " (" : "", role ? role : "", role ? ")" : "",
			(unsigned long)result.chunks_validated,
			(unsigned long)result.bytes_validated);
		return FAILURE;
	}

	printf("VALIDATION: PASSED%s%s%s - %lu chunks, %lu bytes",
	       role ? " (" : "", role ? role : "", role ? ")" : "",
	       (unsigned long)result.chunks_validated,
	       (unsigned long)result.bytes_validated);

	if (result.race_overwrites || result.dma_stale_retries ||
	    result.skipped_steps || result.queue_full_drops ||
	    result.stale_work_skips) {
		printf(" [races=%lu, retries=%lu, skips=%lu, queue_full=%lu, stale_work=%lu]",
		       (unsigned long)result.race_overwrites,
		       (unsigned long)result.dma_stale_retries,
		       (unsigned long)result.skipped_steps,
		       (unsigned long)result.queue_full_drops,
		       (unsigned long)result.stale_work_skips);
	}
	printf("\n");

	if (user_param->data_validation_debug) {
		printf("  Markers: %lu scanned, %lu hit",
		       (unsigned long)result.markers_scanned,
		       (unsigned long)result.markers_hit);
		if (result.markers_scanned > 0) {
			printf(" (%.4f%% hit rate)",
			       100.0 * result.markers_hit /
			       result.markers_scanned);
		}
		printf("\n");

		if (result.skipped_steps)
			printf("  Skipped steps: %lu (marker jumps > 1)\n",
			       (unsigned long)result.skipped_steps);
		if (result.queue_full_drops)
			printf("  Queue full drops: %lu (retried marker events)\n",
			       (unsigned long)result.queue_full_drops);
		if (result.stale_work_skips)
			printf("  Stale queued work: %lu (marker advanced before validation)\n",
			       (unsigned long)result.stale_work_skips);
		if (result.race_overwrites)
			printf("  Race overwrites: %lu (epoch guard suppressions)\n",
			       (unsigned long)result.race_overwrites);
		if (result.dma_stale_retries)
			printf("  DMA stale retries: %lu (tail flush resolved)\n",
			       (unsigned long)result.dma_stale_retries);
	}

	return SUCCESS;
}

void data_validation_destroy(struct pingpong_context *ctx)
{
	if (ctx->memory && ctx->memory->validation_destroy)
		ctx->memory->validation_destroy(ctx->memory);
}
