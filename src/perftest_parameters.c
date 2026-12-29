#include "system_dmabuf_memory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <arpa/inet.h>
#if defined(__FreeBSD__)
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#endif
#include "perftest_parameters.h"
#include "validation_common.h"
#include "mlx5_devx.h"
#include "raw_ethernet_resources.h"
#include "host_memory.h"
#include "mmap_memory.h"
#include "cuda_memory.h"
#include "supa_memory.h"
#include "musa_memory.h"
#include "rocm_memory.h"
#include "ze_memory.h"
#include "neuron_memory.h"
#include "hl_memory.h"
#include "mlu_memory.h"
#include "opencl_memory.h"
#include "dm_memory.h"
#include<math.h>
#ifdef HAVE_RO
#include <stdbool.h>
#include <pci/pci.h>
#endif
#include "numa_loader.h"
#define MAC_LEN (17)
#define ETHERTYPE_LEN (6)
#define MAC_ARR_LEN (6)
#define HEX_BASE (16)
#define DEFAULT_JSON_FILE_NAME "perftest_out.json"
static const char *connStr[] = {"RC","UC","UD","RawEth","XRC","DC","SRD"};
static const char *testsStr[] = {"Send", "Send_imm", "RDMA_Write","RDMA_Write_imm","RDMA_Read","Atomic"};
static const char *portStates[] = {"Nop","Down","Init","Armed","","Active Defer"};
static const char *qp_state[] = {"OFF","ON"};
static const char *exchange_state[] = {"Ethernet","rdma_cm"};
static const char *atomicTypesStr[] = {"CMP_AND_SWAP","FETCH_AND_ADD"};
const char *validationFillStr[] = {"none", "random", "serial", "pattern"};
#ifdef HAVE_HNSDV
static const char *congestStr[] = {"DCQCN","LDCP","HC3","DIP"};
#endif

/******************************************************************************
 * parse_mac_from_str.
 *
 * Description : parse string by format of"XX:XX:XX:XX:XX:XX" to uint8_t array in size 6 for MAC adderes
 *
 *  Parameters :
 *		mac - char*.
 *		*addr - pointer to output array
 *
 * Return Value : SUCCESS, FAILURE.
 ******************************************************************************/
#if defined(__FreeBSD__)
#define strdupa(_s)                                             \
({                                                              \
        char *_d;                                               \
        int _len;                                               \
                                                                \
        _len = strlen(_s) + 1;                                  \
        _d = alloca(_len);                                      \
        if (_d)                                                 \
                memcpy(_d, _s, _len);                           \
        _d;                                                     \
})
#endif

static int parse_mac_from_str(char *mac, u_int8_t *addr)
{
	char tmpMac[MAC_LEN+1];
	char *tmpField;
	int fieldNum = 0;

	if (strlen(mac) != MAC_LEN) {
		fprintf(stderr, "invalid MAC length\n");
		return FAILURE;
	}
	if (addr == NULL) {
		fprintf(stderr, "invalid  output addr array\n");
		return FAILURE;
	}

	strcpy(tmpMac, mac);
	tmpField = strtok(tmpMac, ":");
	while (tmpField != NULL && fieldNum < MAC_ARR_LEN) {
		char *chk;
		int tmpVal;
		tmpVal = strtoul(tmpField, &chk, HEX_BASE);
		if (tmpVal > 0xff) {
			fprintf(stderr, "field %d value %X out of range\n", fieldNum, tmpVal);
			return FAILURE;
		}
		if (*chk != 0) {
			fprintf(stderr, "Non-digit character %c (%0x) detected in field %d\n", *chk, *chk, fieldNum);
			return FAILURE;
		}
		addr[fieldNum++] = (u_int8_t) tmpVal;
		tmpField = strtok(NULL, ":");
	}
	if (tmpField != NULL || fieldNum != MAC_ARR_LEN) {
		fprintf(stderr, "MAC address longer than six fields\n");
		return FAILURE;
	}
	return SUCCESS;
}
static int parse_ethertype_from_str(char *ether_str, uint16_t *ethertype_val)
{
	if (strlen(ether_str) != ETHERTYPE_LEN) {
		fprintf(stderr, "invalid ethertype length\n");
		return FAILURE;
	}
	*ethertype_val = strtoul(ether_str, NULL, HEX_BASE);
	if (!*ethertype_val)
		return FAILURE;
	return SUCCESS;
}

static int parse_flow_label_from_str(struct perftest_parameters *user_param, char *flow_label_str)
{
	int fl_cnt = 1;
	int i;
	const char* sep = NULL;

	sep = strchr(flow_label_str, ',');
	if (sep != NULL)
		do {
			fl_cnt++;
			sep = strchr(sep + 1, ',');
		} while (sep);

	int *flow_label = calloc(fl_cnt + 2, sizeof(int));
	flow_label[0] = fl_cnt;
	flow_label[1] = 0;
	flow_label[2] = strtol(flow_label_str, NULL, 0);
	sep = strchr(flow_label_str, ',');

	for (i = 3; i < fl_cnt + 2; i++) {
		flow_label[i] = strtol(sep + 1, NULL, 0);
		sep = strchr(sep + 1, ',');
	}

	if (user_param->connection_type == RawEth) {
		for (i = 2; i < fl_cnt + 2; i++) {
			if (flow_label[i] < 0) {
				fprintf(stderr," flow label must be non-negative for RawEth\n");
				return -1;
			}
		}
	}

	user_param->flow_label = flow_label;

	return 0;
}

/******************************************************************************
  parse_ip_from_str.
 *
 * Description : Convert from presentation format of an Internet number in nuffer
 starting at CP to the binary network format and store result for
 interface type AF in buffer starting at BUF.
 *
 *  Parameters :
 *		*ip - char* ip string.
 *		*addr - pointer to output array
 *
 * Return Value : SUCCESS, FAILURE.
 *
 ******************************************************************************/
int parse_ip_from_str(char *ip, u_int32_t *addr)
{
	return inet_pton(AF_INET, ip, addr);
}

/******************************************************************************/
int parse_ip6_from_str(char *ip6, struct in6_addr *addr)
{
	return inet_pton(AF_INET6, ip6, addr);
}

/******************************************************************************
 * parse_cpu_list
 *
 * Description: Parse a CPU list string (e.g., "0-3,8,12-15") into a cpu_set_t.
 *              Supports single values, comma-separated lists, and ranges.
 *              No allocations - populates the cpu_set_t directly.
 *
 * Parameters:
 *   cpu_str   - Input string like "0", "0,1,2", "0-3", or "0-3,8,12-15"
 *   cpuset    - Output cpu_set_t to populate
 *
 * Return Value: SUCCESS, FAILURE.
 ******************************************************************************/
static int parse_cpu_list(const char *cpu_str, cpu_set_t *cpuset)
{
	long num_cpus = sysconf(_SC_NPROCESSORS_CONF);
	if (num_cpus < 0) {
		fprintf(stderr, " Failed to get number of CPUs\n");
		return FAILURE;
	}

	CPU_ZERO(cpuset);
	int count = 0;
	const char *p = cpu_str;

	while (*p) {
		char *endptr;
		long start = strtol(p, &endptr, 10);

		if (endptr == p || start < 0) {
			fprintf(stderr, " Invalid CPU number\n");
			return FAILURE;
		}

		if (*endptr == '-') {
			/* Range: start-end */
			long end = strtol(endptr + 1, &endptr, 10);
			if (end < 0) {
				fprintf(stderr, " Invalid CPU range end\n");
				return FAILURE;
			}
			if (start > end) {
				fprintf(stderr, " Invalid CPU range: %ld-%ld (start > end)\n", start, end);
				return FAILURE;
			}
			if (end >= num_cpus) {
				fprintf(stderr, " CPU %ld out of range. System has %ld cores (0-%ld).\n",
					end, num_cpus, num_cpus - 1);
				return FAILURE;
			}
			for (long i = start; i <= end; i++) {
				CPU_SET((int)i, cpuset);
				count++;
			}
		} else {
			/* Single CPU */
			if (start >= num_cpus) {
				fprintf(stderr, " CPU %ld out of range. System has %ld cores (0-%ld).\n",
					start, num_cpus, num_cpus - 1);
				return FAILURE;
			}
			CPU_SET((int)start, cpuset);
			count++;
		}

		if (*endptr == ',')
			endptr++;
		else if (*endptr != '\0') {
			fprintf(stderr, " Invalid character in CPU list: '%c'\n", *endptr);
			return FAILURE;
		}
		p = endptr;
	}

	if (count == 0) {
		fprintf(stderr, " Invalid CPU list format\n");
		return FAILURE;
	}

	return SUCCESS;
}

/******************************************************************************
  check_valid_udp_port.
 ******************************************************************************/
int check_if_valid_udp_port(int udp_port)
{
	return ON;
}
/******************************************************************************
  get cache line size from system
 ******************************************************************************/
static int get_cache_line_size()
{
	int size = 0;
 #if !defined(__FreeBSD__)
	size = sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
	if (size == 0) {
		#if defined(__sparc__) && defined(__arch64__)
		char* file_name =
			"/sys/devices/system/cpu/cpu0/l2_cache_line_size";
		#else
		char* file_name =
			"/sys/devices/system/cpu/cpu0/cache/index0/coherency_line_size";
		#endif

		FILE *fp;
		char line[10];
		fp = fopen(file_name, "r");
		if (fp == NULL) {
			return DEF_CACHE_LINE_SIZE;
		}
		if(fgets(line,10,fp) != NULL) {
			size = atoi(line);
		}
		fclose(fp);
	}
#endif
	// cppcheck-suppress knownConditionTrueFalse
	if (size <= 0)
		size = DEF_CACHE_LINE_SIZE;

	return size;
}
#ifdef HAVE_RO
/******************************************************************************
  Check PCIe Relaxed Ordering

  Stolen from https://github.com/pciutils/pciutils/blob/master/example.c
 ******************************************************************************/
static bool check_pcie_relaxed_ordering_compliant(void) {
	struct pci_access *pacc;
	struct pci_dev *dev;
	bool cpu_is_RO_compliant = true;

	pacc = pci_alloc();
	pci_init(pacc);
	pci_scan_bus(pacc);
	for (dev = pacc->devices; dev && cpu_is_RO_compliant;
	     dev = dev->next) {
		pci_fill_info(dev,
			      PCI_FILL_IDENT | PCI_FILL_BASES | PCI_FILL_CLASS);
		/* https://lore.kernel.org/patchwork/patch/820922/ */
		if ((dev->vendor_id == 0x8086) &&
		    (((dev->device_id >= 0x6f01 && dev->device_id <= 0x6f0e) ||
		      (dev->device_id >= 0x2f01 && dev->device_id <= 0x2f01))))
			cpu_is_RO_compliant = false;
	}
	pci_cleanup(pacc);
	return cpu_is_RO_compliant;
}
#endif
/******************************************************************************
 *
 ******************************************************************************/
static void usage(const char *argv0, VerbType verb, TestType tst, int connection_type)
{
	printf("Usage:\n");

	if (tst != FS_RATE) {
		printf("  %s            start a server and wait for connection\n", argv0);
		printf("  %s <host>     connect to server at <host>\n", argv0);
	} else
		printf("  %s             run a server to measure FS rate \n", argv0);

	printf("\n");
	printf("Note: Some options must match on both server and client for consistent behavior (marked 'SYMMETRIC').\n");

	printf("\n");
	printf("Options:\n");

	if (verb != ATOMIC && connection_type != RawEth) {
		printf("  -a, --all ");
		printf(" Run sizes from 2 till 2^23 (SYMMETRIC)\n");
	}

	if (verb == ATOMIC) {
		printf("  -A, --atomic_type=<type> ");
		printf(" type of atomic operation from {CMP_AND_SWAP,FETCH_AND_ADD} (default FETCH_AND_ADD) (SYMMETRIC)\n");
	}

	if (tst == BW) {
		printf("  -b, --bidirectional ");
		printf(" Measure bidirectional bandwidth (default unidirectional) (SYMMETRIC)\n");
	}

	if (connection_type != RawEth) {
		if (verb == SEND || verb == SEND_IMM) {
			printf("  -c, --connection=<RC/XRC/UC/UD/DC/SRD> ");
			printf(" Connection type RC/XRC/UC/UD/DC/SRD (default RC) (SYMMETRIC)\n");
		} else if (verb == WRITE || verb == WRITE_IMM) {
			printf("  -c, --connection=<RC/XRC/UC/DC/SRD> ");
			printf(" Connection type RC/XRC/UC/DC/SRD (default RC) (SYMMETRIC)\n");
		} else if (verb == READ) {
			printf("  -c, --connection=<RC/XRC/DC/SRD> ");
			printf(" Connection type RC/XRC/DC/SRD (default RC) (SYMMETRIC)\n");
		} else if (verb == ATOMIC) {
			printf("  -c, --connection=<RC/XRC/DC> ");
			printf(" Connection type RC/XRC/DC (default RC) (SYMMETRIC)\n");
		}
		#ifdef HAVE_DCS
		printf("      --log_dci_streams=<log_num_dci_stream_channels> (default 0) ");
		printf(" Run DC initiator as DCS instead of DCI with <log_num dci_stream_channels>\n");
		printf("      --log_active_dci_streams=<log_num_active_dci_stream_channels> (default log_num_dci_stream_channels)\n");
		#endif
		#ifdef HAVE_AES_XTS
		printf("	  --aes_xts Runs traffic with AES_XTS feature (encryption)\n");
		printf("	  --encrypt_on_tx Runs traffic with encryption on tx (default decryption on tx)\n");
		printf("	  --sig_before Puts signature on data before encrypting it (default after)\n");
		printf("      --aes_block_size=<512,520,4048,4096,4160> (default 512)\n");
		printf("	  --data_enc_keys_number=<number of data encryption keys> (default 1)\n");
		printf("	  --kek_path path to the key encryption key file\n");
		printf("	  --credentials_path path to the credentials file\n");
		printf("	  --data_enc_key_app_path path to the data encryption key app\n");
		#endif
		#ifdef HAVE_SIG_OFFLOAD
		printf("	  --sig_offload Enable T10-DIF signature offload (data integrity) feature\n");
		#endif
	}

	if (tst == LAT) {
		printf("  -C, --report-cycles ");
		printf(" report times in cpu cycle units (default microseconds)\n");
	}

	printf("  -d, --ib-dev=<dev> ");
	printf(" Use IB device <dev> (default first device found)\n");

	printf("  -D, --duration ");
	printf(" Run test for a customized period of seconds. (SYMMETRIC)\n");

	if (verb != WRITE && connection_type != RawEth) {
		printf("  -e, --events ");
		printf(" Sleep on CQ events (default poll)\n");

		printf("  -X, --vector=<completion vector> ");
		printf(" Set <completion vector> used for events\n");
	}

	printf("  -f, --margin ");
	printf(" measure results within margins. (default=2sec) (SYMMETRIC)\n");

	printf("  -F, --CPU-freq ");
	printf(" Do not show a warning even if cpufreq_ondemand module is loaded, and cpu-freq is not on max.\n");

	if (verb == SEND && tst != FS_RATE) {
		printf("  -g, --mcg ");
		printf(" Send messages to multicast group with 1 QP attached to it. (SYMMETRIC)\n");
		printf("         When there is no multicast gid specified, a default IPv6 typed gid will be used.\n");
	}

	printf("  -h, --help ");
	printf(" Show this help screen.\n");

	if (tst == LAT || tst == LAT_BY_BW || tst == FS_RATE) {
		printf("  -H, --report-histogram ");
		printf(" Print out all results (default print summary only)\n");
	}

	printf("  -i, --ib-port=<port> ");
	printf(" Use port <port> of IB device (default %d)\n",DEF_IB_PORT);

	if (verb != READ && verb != ATOMIC) {
		printf("  -I, --inline_size=<size> ");
		printf(" Max size of message to be sent in inline\n");
	}

	if (tst == BW || tst == LAT_BY_BW) {
		printf("  -l, --post_list=<list size>\n");
		printf(" Post list of send WQEs of <list size> size (instead of single post)\n");
		printf("      --recv_post_list=<list size>");
		printf(" Post list of receive WQEs of <list size> size (instead of single post)\n");
	}

	if (tst != FS_RATE) {
		printf("  -L, --hop_limit=<hop_limit> ");
		printf(" Set hop limit value (ttl for IPv4 RawEth QP). Values 0-255 (default %d)\n", DEF_HOP_LIMIT);

		if (connection_type == RawEth) {
			printf("  -m, --mtu=<mtu> ");
			printf(" MTU size : 64 - 9600 (default port mtu) (SYMMETRIC)\n");
		} else {
			printf("  -m, --mtu=<mtu> ");
			printf(" MTU size : 256 - 4096 (default port mtu) (SYMMETRIC)\n");
		}

		if (verb == SEND) {
			printf("  -M, --MGID=<multicast_gid> ");
			printf(" In multicast, uses <multicast_gid> as the group MGID.\n");

			if (tst == BW) {
				printf("      --connectionless ");
				printf(" Open a connectionless server instance for multicast traffic.\n");
			}
		}
	}

	printf("  -n, --iters=<iters> ");
	printf(" Number of exchanges (at least %d, default %d) (SYMMETRIC)\n", MIN_ITER, ((verb == WRITE || verb == WRITE_IMM) && (tst == BW)) ? DEF_ITERS_WB : DEF_ITERS);

	if (tst == BW) {
		printf("  -N, --noPeak");
		printf(" Cancel peak-bw calculation (default with peak up to 10000000 messages in total)\n");
	}

	if (verb == READ || verb == ATOMIC) {
		printf("  -o, --outs=<num> ");
		printf(" num of outstanding read/atom(default max of device)\n");
	}

	if (tst == BW && connection_type != RawEth) {
		printf("  -O, --dualport ");
		printf(" Run test in dual-port mode. (SYMMETRIC)\n");
	}

	printf("  -p, --port=<port> ");
	printf(" Listen on/connect to port <port> (default %d) (SYMMETRIC)\n",DEF_PORT);

	if (tst == BW ) {
		printf("  -q, --qp=<num of qp's>  Num of qp's(default %d) (SYMMETRIC)\n", DEF_NUM_QPS);
		printf("  -Q, --cq-mod ");
		printf(" Generate Cqe only after <--cq-mod> completion\n");
	}

	if (has_recv_comp(verb) && tst != FS_RATE) {
		printf("  -r, --rx-depth=<dep> ");
		printf(" Rx queue size (default %d).",DEF_RX_SEND);
		printf(" If using srq, rx-depth controls max-wr size of the srq\n");
	}

	if (connection_type != RawEth) {
		printf("  -R, --rdma_cm ");
		printf(" Connect QPs with rdma_cm and run test on those QPs\n");
	}

	if (verb != ATOMIC) {
		printf("  -s, --size=<size> ");
		printf(" Size of message to exchange (default %d) (SYMMETRIC)\n", tst == LAT ? DEF_SIZE_LAT : DEF_SIZE_BW);
	}

	if (tst != FS_RATE) {
		printf("  -S, --sl=<sl> ");
		printf(" SL (default %d)\n",DEF_SL);

		if (tst == BW || tst == LAT_BY_BW) {
			printf("  -t, --tx-depth=<dep> ");
			printf(" Size of tx queue (default %d)\n", tst == LAT ? DEF_TX_LAT : DEF_TX_BW);
		}

		printf("  -T, --tos=<tos value> ");
		printf(" Set <tos_value> to RDMA-CM QPs. available only with -R flag. values 0-256 (default off)\n");
	}

	printf("  -u, --qp-timeout=<timeout> ");
	printf(" QP timeout, timeout value is 4 usec * 2 ^(timeout), default %d\n",DEF_QP_TIME);

	if (tst == LAT || tst == LAT_BY_BW || tst == FS_RATE) {
		printf("  -U, --report-unsorted ");
		printf(" (implies -H) print out unsorted results (default sorted)\n");
	}

	printf("  -V, --version ");
	printf(" Display version number\n");

	if (tst == BW) {
		printf("  -w, --limit_bw=<value> ");
		printf(" Set verifier limit for bandwidth\n");
	}

	printf("  -W, --report-counters=<list of counter names> ");
	printf(" Report performance counter change (example: \"counters/port_xmit_data,hw_counters/out_of_buffer\")\n");

	if (connection_type != RawEth) {
		printf("  -x, --gid-index=<index> ");
		printf(" Test uses GID with GID index\n");
	}

	if (tst == BW) {
		printf("  -y, --limit_msgrate=<value> ");
		printf(" Set verifier limit for Msg Rate\n");

		printf("      --disable_dynamic_polling ");
		printf(" Disable dynamic CQE polling adaptation (default enabled)\n");

		printf("      --data_validation[=async|sync] ");
		printf(" Enable data validation. Defaults to async when no kind is given\n");
		printf("                         ");
		printf(" async: validate out of band, does not throttle the sender. Requires RC and ATOMIC\n");
		printf("                         ");
		printf("        support, and tx_depth must be same on both sides\n");
		printf("                         ");
		printf(" In DURATION mode, bytes_validated = duration/(duration-2*margin) * iters * size\n");
		printf("                         ");
		printf(" Both ends must advertise the same async validation protocol version;\n");
		printf("                         ");
		printf(" perftest package versions may differ when that protocol matches;\n");
		printf("                         ");
		printf(" a peer with a different protocol is refused before allocation\n");
		printf("                         ");
		printf(" sync: validate inline on the receive path, works on any transport and device\n");
		printf("                         ");
		printf("       but throttles the sender. Send BW or write BW with immediate only\n");
		printf("                         ");
		printf("       Requires post_list == tx_depth and recv_post_list == rx_depth\n");
		printf("      --data_validation_fill=<random|serial|pattern> ");
		printf(" How sync data validation generates the payload. Random by default\n");
		printf("                         ");
		printf(" serial: sequential numeric series, see --data_start_value\n");
		printf("                         ");
		printf(" pattern: contents of the file given by --payload_file_path\n");
		printf("      --data_start_value ");
		printf(" Starting value for serial data validation. Set to 0 by default\n");
		printf("      --dump_full_buffers ");
		printf(" Dump the full buffers on a data validation failure, not only the\n");
		printf("                         ");
		printf(" mismatching DWORDs. A failure under -a can reach tens of megabytes\n");
		printf("      --data_validation_debug ");
		printf(" Enable verbose debug output for data validation\n");
	}

	if (connection_type != RawEth) {
		printf("  -z, --comm_rdma_cm ");
		printf(" Communicate with rdma_cm module to exchange data - use regular QPs (SYMMETRIC)\n");
	}

	/*Long flags*/
	putchar('\n');

	printf("      --out_json ");
	printf(" Save the report in a json file\n");

	printf("      --out_json_file=<file> ");
	printf(" Name of the report json file. (Default: %s in the working directory) \n",DEFAULT_JSON_FILE_NAME);

	printf("      --cpu_util ");
	printf(" Show CPU Utilization in report, valid only in Duration mode \n");

	printf("      --cqe_poll ");
	printf(" Number of CQEs polled per iteration \n");

	#ifdef HAVE_REG_MR_EX
	printf("      --tph_mem=<memory_type> ");
	printf(" Use TPH with 'persistent'/'pm' or 'volatile'/'vm' memory type\n");
	printf("      --cpu_id=<cpu_core_id> ");
	printf(" Specify the CPU core ID that should handle the request.\n");
	printf("      --ph=<processing_hints> ");
	printf(" Specify processing hints: 0=Bidirectional, 1=Requester, 2=Target(Completer), 3=Target with priority.\n");
	#endif

	#ifdef HAVE_HNSDV
	printf("      --congest_type=<DCQCN, LDCP, HC3, DIP> ");
	printf(" Use the hnsdv interface to set congestion control algorithm.\n");
	#endif

	if (connection_type != RawEth) {
		printf("      --pin_cores=<cpu_list> ");
		printf("Set CPU affinity. Accepts: single (0), list (0, 1, 2), range (0-3), or mixed (0-3,8,12-15).\n");

		printf("      --numa_node=<numa_node_id> ");
		printf("Specify the NUMA node ID that should run the test.\n");
		printf("      --disable_numa ");
		printf("Disable NUMA auto-detection and binding.\n");
	}

	if (tst != FS_RATE) {
		printf("      --dlid ");
		printf(" Set a Destination LID instead of getting it from the other side.\n");
	}

	if (connection_type != RawEth) {
		printf("      --dont_xchg_versions ");
		printf(" Do not exchange versions and MTU with other side \n");
	}

	if (tst != FS_RATE) {
		printf("      --force-link=<value> ");
		printf(" Force the link(s) to a specific type: IB or Ethernet.\n");
	}

	if ((verb == SEND || verb == SEND_IMM) && !(connection_type == RawEth && tst == BW)) {
		printf("      --use-srq ");
		printf(" Use a Shared Receive Queue. --rx-depth controls max-wr size of the SRQ \n");
	}

	#ifdef HAVE_TD_API
	printf("      --no_lock ");
	printf(" No lock in IO, including post send, post recv, post srq recv and poll cq \n");
	#endif

	#ifdef HAVE_OOO_RECV_WRS
	printf("      --no_enhanced_reorder ");
	printf(" Disable the receiver capability to consume out-of-order WRs. (SYMMETRIC)\n");
	#endif

	if (connection_type != RawEth) {
		printf("      --ipv6 ");
		printf(" Use IPv6 GID. Default is IPv4\n");
		printf("      --ipv6-addr (SYMMETRIC)");
		printf(" Use IPv6 address for parameters negotiation. Default is IPv4\n");
	}

	// please note it is a different source_ip from raw_ethernet case
	if (connection_type != RawEth) {
		printf("      --bind_source_ip ");
		printf(" Source IP of the interface used for connection establishment. By default taken from routing table.\n");
		printf(" --ipv6-addr flag must be used when specifying an IPv6 source IP.\n");
	}


	if (tst == LAT) {
		printf("      --latency_gap=<delay_time> ");
		printf(" delay time between each post send\n");
	}

	if (connection_type != RawEth) {
		printf("      --mmap=file ");
		printf(" Use an mmap'd file as the buffer for testing P2P transfers.\n");
		printf("      --mmap-offset=<offset> ");
		printf(" Use an mmap'd file as the buffer for testing P2P transfers.\n");
	}

	if (tst == BW) {
		printf("      --mr_per_qp ");
		printf(" Create memory region for each qp.\n");
	}

	#if defined HAVE_EX_ODP
	printf("      --odp ");
	printf(" Use On Demand Paging instead of Memory Registration.\n");
	#endif

	printf("      --output=<units>");
	printf(" Set verbosity output level: bandwidth , message_rate, latency \n");

	if (connection_type != RawEth && !((verb == WRITE || verb == WRITE_IMM) && tst == LAT)) {
		printf("      --payload_file_path=<payload_txt_file_path>");
		printf(" Set the payload by passing a txt file containing a pattern in the next form(little endian): '0xaaaaaaaa,0xbbbbbbbb,...' .\n");
	}

	printf(" Latency measurement is Average calculation \n");

	printf("      --use_old_post_send");
	printf(" Use old post send flow (ibv_post_send).\n");

	if (tst != FS_RATE) {
		printf("      --perform_warm_up");
		printf(" Perform some iterations before start measuring in order to warming-up memory cache, valid in Atomic, Read and Write BW tests\n");

		printf("      --pkey_index=<pkey index> PKey index to use for QP\n");
	}

	if ( tst == BW ) {
		printf("      --report-both ");
		printf(" Report RX & TX results separately on Bidirectional BW tests\n");

		printf("      --report_gbits ");
		printf(" Report Max/Average BW of test in Gbit/sec (instead of MiB/sec) (SYMMETRIC)\n");
		printf("        Note: MiB=2^20 byte, while Gb=10^9 bits. Use these formulas for conversion:\n");
		printf("        Factor=10^9/(2^20*8)=119.2; MiB=Gb_result * factor; Gb=MiB_result / factor\n");

		if (connection_type != RawEth) {
			printf("      --qp-histogram ");
			printf(" Report per-QP work distribution for complete "
				"Duration windows\n");
			printf("      "
				"--qp-histogram-interval-ms=<milliseconds> ");
			printf(" Window size (default: %d, minimum: %d)\n",
			       DEF_QP_HISTOGRAM_INTERVAL_MS,
			       MIN_QP_HISTOGRAM_INTERVAL_MS);
			printf("      --qp-histogram-core=<cpu> ");
			printf(" Pin the histogram reporter thread to a CPU\n");
			printf("      --qp-histogram-full ");
			printf(" Print every QP instead of compact output for "
				"large QP counts\n");
			printf("      --qp-histogram-file=<file> ");
			printf(" Also write complete histogram windows as "
				"NDJSON\n");
		}

		if (connection_type != RawEth) {
			printf("      --report-per-port ");
			printf(" Report BW data on both ports when running Dualport and Duration mode\n");
		}

		printf("      --reversed ");
		printf(" Reverse traffic direction - Server send to client (SYMMETRIC)\n");
	}

	if (tst == BW || (tst == LAT && (verb == WRITE || verb == WRITE_IMM))) {
		printf("      --run_infinitely ");
		printf(" Run test forever, print results every <duration> seconds (SYMMETRIC)\n");
	}

	if (connection_type != RawEth) {
		printf("      --retry_count=<value> ");
		printf(" Set retry count value in rdma_cm mode\n");
	}

	if (tst != FS_RATE) {
		printf("      --tclass=<value> ");
		printf(" Set the Traffic Class in GRH (if GRH is in use)\n");

		if (connection_type != RawEth) {
			printf("      --flow_label=<fl0,fl1,fl2,...> ");
			printf(" Set the flow_label in GRH for each qp in roundrobin method(if GRH is in use)\n");
		}

		if (cuda_memory_supported()) {
			printf("      --use_cuda=<cuda device id>");
			printf(" Use CUDA specific device for GPUDirect RDMA testing\n");
			printf("      --cuda_mem_type=<value>");
			printf(" Set CUDA memory type <value>=0(device),1(managed),4(malloc),5(VMM non-localized GDR); default is auto (VMM with fallback to device); 0 forces the legacy device path\n");

			printf("      --use_cuda_bus_id=<cuda full BUS id>");
			printf(" Use CUDA specific device, based on its full PCIe address, for GPUDirect RDMA testing\n");

			if (cuda_memory_dmabuf_supported()) {
				printf("      --use_cuda_dmabuf");
				printf(" Use CUDA DMA-BUF for GPUDirect RDMA testing\n");
				printf("      --use_cuda_pcie_mapping");
				printf(" Use CUDA DMABUF handle mapping via PCIe BAR1\n");
				if (data_direct_supported()) {
					printf("      --use_data_direct");
					printf(" Use Data-Direct CUDA DMA-BUF for GPUDirect RDMA testing\n");
				}
			}
		}

		if (supa_memory_supported()) {
			printf("      --use_supa=<supa device id>");
			printf(" Use SUPA specific device for GPUDirect RDMA testing\n");

			printf("      --use_supa_bus_id=<supa full BUS id>");
			printf(" Use SUPA specific device, based on its full PCIe address, for GPUDirect RDMA testing\n");

			if (supa_memory_dmabuf_supported()) {
				printf("      --use_supa_dmabuf");
				printf(" Use SUPA DMA-BUF for GPUDirect RDMA testing\n");
			}
		}

		if (musa_memory_supported()) {
			printf("      --use_musa=<musa device id>");
			printf(" Use MUSA specific device for GPUDirect RDMA testing\n");

			printf("      --use_musa_bus_id=<musa full BUS id>");
			printf(" Use MUSA specific device, based on its full PCIe address, for GPUDirect RDMA testing\n");

			if (musa_memory_dmabuf_supported()) {
				printf("      --use_musa_dmabuf");
				printf(" Use MUSA DMA-BUF for GPUDirect RDMA testing\n");
				printf("      --use_musa_pcie_mapping");
				printf(" Use MUSA DMABUF handle mapping via PCIe BAR1\n");
			}
		}

		if (rocm_memory_supported()) {
			printf("      --use_rocm=<rocm device id>");
			printf(" Use selected ROCm device for GPUDirect RDMA testing\n");

			printf("      --use_rocm_bus_id=<rocm full BUS id>");
			printf(" Use ROCm specific device, based on its full PCIe address (domain:bus:device.function), for GPUDirect RDMA testing\n");

			if (rocm_memory_dmabuf_supported()) {
				printf("      --use_rocm_dmabuf");
				printf(" Use ROCm DMA-BUF for GPUDirect RDMA testing\n");
			}
		}

		if (ze_memory_supported()) {
			printf("      --use_ze=<level zero device id>");
			printf(" Use selected Intel GPU (Level Zero, dma-buf) for GPUDirect RDMA testing\n");
		}

		if (neuron_memory_supported()) {
			printf("      --use_neuron=<logical neuron core id>");
			printf(" Use selected logical neuron core for NeuronDirect RDMA testing\n");

			if (neuron_memory_dmabuf_supported()) {
				printf("      --use_neuron_dmabuf");
				printf(" Use DMA-BUF for HW accelerator direct RDMA testing\n");
			}
		}

		if (hl_memory_supported()) {
			printf("      --use_hl=<hl device id>");
			printf(" Use selected Habana Labs device for RDMA testing\n");
		}

		if (mlu_memory_supported()) {
			printf("      --use_mlu=<mlu device id>");
			printf(" Use selected MLU device for MLUDirect RDMA testing\n");

			if (mlu_memory_dmabuf_supported()) {
				printf("      --use_mlu_dmabuf");
				printf(" Use DMA-BUF for HW accelerator direct RDMA testing\n");
			}
		}

		if (opencl_memory_supported()) {
			printf("      --use_opencl=<opencl device id>");
			printf(" Use OpenCl specific device for GPUDirect RDMA testing\n");
			printf("      --opencl_platform_id=<opencl platform id>");
			printf(" Use OpenCl specific platform ID\n");
		}

		if (dm_memory_dmabuf_supported()) {
			printf("      --use_ib_dm_dmabuf=<ib_device>");
			printf(" Use device memory with DMA-BUF export for RDMA testing\n");
		}

		if (cuda_memory_supported() ||
		    opencl_memory_supported()) {
			printf("      --gpu_touch=<once\\infinite> ");
			printf(" Set GPU touch mode to test memory accesses during the testing process.\n");
		}

		printf("      --use_cc_unprotected");
		printf(" Allow unprotected memory allocation for CoCo guests\n");

		if (system_dmabuf_memory_supported()) {
			printf("      --use_sys_dmabuf");
			printf(" Use system-memory DMA-heap dma-buf MR (ibv_reg_dmabuf_mr)\n");
		}

		printf("      --use_hugepages ");
		printf(" Use Hugepages instead of contig, memalign allocations.\n");
	}

	if (verb == WRITE || verb == WRITE_IMM || verb == READ) {
		printf("      --use-null-mr ");
		printf(" Allocate a null memory region with ibv_alloc_null_mr.\n");
	}

	if (connection_type != RawEth) {
		printf("      --mr_iova=<addr> ");
		printf(" Register the test buffer MR at IOVA <addr> instead of its virtual address.\n");
		printf("                         <addr> must have the same page offset as the buffer. Disables inline.\n");
	}

	if (tst == BW || tst == LAT_BY_BW) {
		printf("      --wait_destroy=<seconds> ");
		printf(" Wait <seconds> before destroying allocated resources (QP/CQ/PD/MR..)\n");

		#if defined HAVE_RO
		printf("      --disable_pcie_relaxed");
		printf(" Disable PCIe relaxed ordering\n");
		#endif
		printf("\n Rate Limiter:\n");
		printf("      --burst_size=<size>");
		printf(" Set the amount of messages to send in a burst when using rate limiter\n");

		printf("      --typical_pkt_size=<bytes>");
		printf(" Set the size of packet to send in a burst. Only supports PP rate limiter\n");

		printf("      --rate_limit=<rate>");
		printf(" Set the maximum rate of sent packages. default unit is [Gbps]. use --rate_units to change that.\n");

		printf("      --rate_units=<units>");
		printf(" [Mgp] Set the units for rate limit to MiBps (M), Gbps (g) or pps (p). default is Gbps (g).\n");
		printf("        Note (1): pps not supported with HW limit.\n");
		printf("        Note (2): When using PP rate_units is forced to Kbps.\n");

		printf("      --rate_limit_type=<type>");
		printf(" [HW/SW/PP] Limit the QP's by HW, PP or by SW. Disabled by default. When rate_limit is not specified HW limit is Default.\n");
		printf("        Note: in Latency under load test SW rate limit is forced\n");

	}
	#if defined HAVE_OOO_ATTR
	printf("      --use_ooo ");
	printf(" Use out of order data placement\n");
	#endif

	if ((tst == LAT || tst == BW) && verb == WRITE) {
		printf("      --write_with_imm ");
		printf(" Use write-with-immediate verb instead of write (SYMMETRIC)\n");

		#ifdef HAVE_SRD_WITH_UNSOLICITED_WRITE_RECV
		printf("      --unsolicited_write ");
		printf(" Use unsolicited receive for write-with-immediate\n");
		#endif
	}

	if ((tst == LAT || tst == BW) && verb == SEND) {
		printf("      --send_with_imm ");
		printf(" Use send-with-immediate verb instead of send\n");
	}

	putchar('\n');
}
/******************************************************************************
  usage
 ******************************************************************************/
void usage_raw_ethernet(TestType tst)
{
	printf("  Raw Ethernet options :\n");
	printf("  -B, --source_mac ");
	printf(" source MAC address by this format XX:XX:XX:XX:XX:XX **MUST** be entered \n");

	printf("  -E, --dest_mac ");
	printf(" destination MAC address by this format XX:XX:XX:XX:XX:XX **MUST** be entered \n");

	printf("  -G, --use_rss ");
	printf(" use RSS on server side. need to open 2^x qps (using -q flag. default is -q 2). open 2^x clients that transmit to this server\n");

	printf("  -J, --dest_ip ");
	#ifdef HAVE_IPV6
	printf(" destination ip address by this format X.X.X.X for IPv4 or X:X:X:X:X:X for IPv6 (using to send packets with IP header)\n");
	#else
	printf(" destination ip address by this format X.X.X.X (using to send packets with IP header)\n");
	#endif

	printf("  -j, --source_ip ");
	#ifdef HAVE_IPV6
	printf(" source ip address by this format X.X.X.X for IPv4 or X:X:X:X:X:X for IPv6 (using to send packets with IP header)\n");
	#else
	printf(" source ip address by this format X.X.X.X (using to send packets with IP header)\n");
	#endif

	printf("  -K, --dest_port ");
	printf(" destination port number (using to send packets with UDP header as default, or you can use --tcp flag to send TCP Header)\n");

	printf("  -k, --source_port ");
	printf(" source port number (using to send packets with UDP header as default, or you can use --tcp flag to send TCP Header)\n");

	printf("  -Y, --ethertype ");
	printf(" ethertype value in the ethernet frame by this format 0xXXXX\n");

	printf("  -Z, --server ");
	printf(" choose server side for the current machine (--server/--client must be selected )\n");

	printf("      --vlan_en ");
	printf(" insert vlan tag in ethernet header.\n");

	printf("      --vlan_pcp ");
	printf(" specify vlan_pcp value for vlan tag, 0~7. 8 means different vlan_pcp for each packet\n");

	if (tst != FS_RATE) {
		printf("  -P, --client ");
		printf(" choose client side for the current machine (--server/--client must be selected)\n");

		printf("  -v, --mac_fwd ");
		printf(" run mac forwarding test \n");

		printf("      --flows");
		printf(" set number of TCP/UDP flows, starting from <src_port, dst_port>. \n");

		printf("      --flows_burst");
		printf(" set number of burst size per TCP/UDP flow. \n");

		printf("      --promiscuous");
		printf(" run promiscuous mode.\n");

		printf("      --reply_every ");
		printf(" in latency test, receiver pong after number of received pings\n");

		#if defined HAVE_SNIFFER
		printf("      --sniffer");
		printf(" run sniffer mode.\n");
		#endif

		printf("      --flow_label ");
		printf(" IPv6 flow label\n");

	}

	printf("      --tcp ");
	printf(" send TCP Packets. must include IP and Ports information.\n");

	#ifdef HAVE_IPV6
	printf("      --raw_ipv6 ");
	printf(" send IPv6 Packets.\n");
	#endif

	if (tst == BW) {
		printf("      --raw_mcast ");
		printf(" send raw ethernet multicast traffic. No need to specify dest MAC address\n");

		printf("\n  Raw Ethernet BW receive steering :\n");
		printf("   The receiver installs each flow rule once and gives the rules to the QPs round-robin,\n");
		printf("   so every frame completes once. -q sets the number of sending QPs; QPs that own no\n");
		printf("   rule post no receives. --promiscuous adds one default rule, --sniffer uses one sniffer\n");
		printf("   rule and --raw_mcast one group attachment; these modes are mutually exclusive and count\n");
		printf("   every frame they capture, including unrelated traffic. --mac_fwd runs on a single QP\n");
		printf("   (-q 1). --dualport and --use-srq are not supported.\n");
	}

	printf("\n");

}
/******************************************************************************
 *
 ******************************************************************************/
static void init_perftest_params(struct perftest_parameters *user_param)
{
	user_param->port		= DEF_PORT;
	user_param->ib_port		= DEF_IB_PORT;
	user_param->ib_port2		= DEF_IB_PORT2;
	user_param->link_type		= LINK_UNSPEC;
	user_param->link_type2		= LINK_UNSPEC;
	user_param->size		= (user_param->tst == BW ) ? DEF_SIZE_BW : DEF_SIZE_LAT;
	user_param->tx_depth		= (user_param->tst == BW || user_param->tst == LAT_BY_BW ) ? DEF_TX_BW : DEF_TX_LAT;
	user_param->qp_timeout		= DEF_QP_TIME;
	user_param->test_method		= RUN_REGULAR;
	user_param->cpu_freq_f		= OFF;
	user_param->connection_type	= (user_param->connection_type == RawEth) ? RawEth : RC;
	user_param->use_null_mr		= 0;
	user_param->use_mr_iova		= 0;
	user_param->mr_iova		= 0;
	user_param->use_event		= OFF;
	user_param->eq_num		= 0;
	user_param->use_eq_num		= OFF;
	user_param->num_of_qps		= DEF_NUM_QPS;
	user_param->gid_index		= DEF_GID_INDEX;
	user_param->gid_index2		= DEF_GID_INDEX;
	user_param->use_gid_user	= 0;
	user_param->inline_size		= DEF_INLINE;
	user_param->inline_size_requested = 0;
	user_param->use_mcg		= OFF;
	user_param->use_rdma_cm		= OFF;
	user_param->work_rdma_cm	= OFF;
	user_param->rx_depth		= (user_param->verb == SEND ||
					   user_param->verb == SEND_IMM ||
					   user_param->verb == WRITE ||
					   user_param->verb == WRITE_IMM)
					   ? DEF_RX_SEND : DEF_RX_RDMA;
	user_param->duplex		= OFF;
	user_param->noPeak		= OFF;
	user_param->req_cq_mod		= 0;
	user_param->req_size 		= 0;
	user_param->cq_mod		= DEF_CQ_MOD;
	user_param->iters		= (user_param->tst == BW && (user_param->verb == WRITE || user_param->verb == WRITE_IMM))
						? DEF_ITERS_WB : DEF_ITERS;
	user_param->dualport		= OFF;
	user_param->post_list		= 1;
	user_param->recv_post_list	= 1;
	user_param->use_srq		= OFF;
	user_param->use_xrc		= OFF;
	user_param->use_rss		= OFF;
	user_param->srq_exists		= OFF;
	user_param->duration		= DEF_DURATION;
	user_param->margin		= DEF_INIT_MARGIN;
	user_param->test_type		= ITERATIONS;
	user_param->state		= START_STATE;
	user_param->tos			= DEF_TOS;
	user_param->hop_limit		= DEF_HOP_LIMIT;
	user_param->mac_fwd		= OFF;
	user_param->report_fmt		= MBS;
	user_param->report_both		= OFF;
	user_param->is_reversed		= OFF;
	user_param->is_limit_bw		= OFF;
	user_param->limit_bw		= 0;
	user_param->is_limit_msgrate	= OFF;
	user_param->limit_msgrate	= 0;
	user_param->pkey_index		= 0;
	user_param->raw_qos		= 0;
	user_param->tcp			= 0;
	user_param->burst_size		= 0;
	user_param->typical_pkt_size	= 0;
	user_param->rate_limit		= 0;
	user_param->valid_hw_rate_limit_index = 0;
	user_param->rate_units		= GIGA_BIT_PS;
	user_param->rate_limit_type	= DISABLE_RATE_LIMIT;
	user_param->is_rate_limit_type  = 0;
	user_param->data_enc_keys_number = 1;
	user_param->log_dci_streams = 0;
	user_param->log_active_dci_streams = 0;
	user_param->output		= -1;
	user_param->memory_type		= MEMORY_HOST;
	user_param->memory_create	= host_memory_create;
	user_param->cuda_device_id	= 0;
	user_param->cuda_device_bus_id	= NULL;
	user_param->use_cuda_dmabuf	= 0;
	user_param->use_cuda_pcie_mapping = 0;
	user_param->supa_device_id	= 0;
	user_param->supa_device_bus_id	= NULL;
	user_param->use_supa_dmabuf	= 0;
	user_param->musa_device_id	= 0;
	user_param->musa_device_bus_id	= NULL;
	user_param->use_musa_dmabuf	= 0;
	user_param->use_musa_pcie_mapping = 0;
	user_param->use_rocm_dmabuf = 0;
	user_param->use_data_direct	= 0;
	user_param->cuda_mem_type       = CUDA_MEM_AUTO;
	user_param->rocm_device_id	= 0;
	user_param->rocm_device_bus_id	= NULL;
	user_param->ze_device_id	= 0;
	user_param->neuron_core_id	= 0;
	user_param->mlu_device_id	= 0;
	user_param->use_mlu_dmabuf	= 0;
	user_param->opencl_platform_id	= 0;
	user_param->opencl_device_id	= 0;
	user_param->dm_ib_devname	= NULL;
	user_param->use_ib_dm_dmabuf	= 0;
	user_param->use_system_dmabuf	= 0;
	user_param->gpu_touch		= GPU_NO_TOUCH;
	user_param->mmap_file		= NULL;
	user_param->mmap_offset		= 0;
	user_param->use_cc_unprotected = 0;
	user_param->iters_per_port[0]	= 0;
	user_param->iters_per_port[1]	= 0;
	user_param->wait_destroy	= 0;
	user_param->is_old_raw_eth_param = 0;
	user_param->is_new_raw_eth_param = 0;
	user_param->reply_every		= 1;
	user_param->vlan_en             = OFF;
	user_param->vlan_pcp		= 1;
	user_param->print_eth_func 	= &print_ethernet_header;

	if (user_param->tst == LAT) {
		user_param->r_flag->unsorted	= OFF;
		user_param->r_flag->histogram	= OFF;
		user_param->r_flag->cycles	= OFF;
	}

	if (user_param->tst == FS_RATE) {
		user_param->r_flag->cycles	= OFF;
	}

	if (user_param->verb == ATOMIC) {
		user_param->atomicType	= FETCH_AND_ADD;
		user_param->size	= DEF_SIZE_ATOMIC;
	}

	user_param->cpu_util			= 0;
	user_param->out_json			= 0;
	user_param->out_json_file_name = strdup(DEFAULT_JSON_FILE_NAME);
	user_param->qp_histogram		= OFF;
	user_param->qp_histogram_interval_ms = DEF_QP_HISTOGRAM_INTERVAL_MS;
	user_param->qp_histogram_core		= -1;
	user_param->qp_histogram_full		= OFF;
	user_param->qp_histogram_file		= NULL;
	user_param->cpu_util_data.enable	= 0;
	user_param->retry_count			= DEF_RETRY_COUNT;
	user_param->dont_xchg_versions		= 0;
	user_param->ipv6			= 0;
	user_param->ai_family			= AF_INET;
	user_param->report_per_port		= 0;
	user_param->use_odp			= 0;
	user_param->use_hugepages		= 0;
	user_param->use_old_post_send		= 0;
	user_param->use_promiscuous		= 0;
	user_param->use_sniffer			= 0;
	user_param->check_alive_exited		= 0;
	user_param->raw_mcast			= 0;
	user_param->cache_line_size		= get_cache_line_size();
	user_param->cycle_buffer		= sysconf(_SC_PAGESIZE);

	if (user_param->cycle_buffer <= 0) {
		user_param->cycle_buffer = DEF_PAGE_SIZE;
	}
	user_param->mr_per_qp			= 0;
	user_param->dlid			= 0;
	user_param->traffic_class		= 0;
	user_param->flow_label			= NULL;
	user_param->flows			= DEF_FLOWS;
	user_param->flows_burst			= 1;
	user_param->perform_warm_up		= 0;
	user_param->use_ooo			= 0;
	user_param->disable_pcir		= 0;
	user_param->source_ip			= NULL;
	user_param->has_source_ip		= 0;
	user_param->use_write_with_imm		= 0;
	user_param->use_send_with_imm		= 0;
	user_param->use_unsolicited_write = 0;
	user_param->congest_type	= OFF;
	user_param->no_lock		= OFF;
	user_param->use_enhanced_reorder		= OFF;
	user_param->no_enhanced_reorder		= OFF;
	user_param->connectionless		= OFF;
	user_param->cqe_poll		= CTX_POLL_BATCH;
	user_param->use_cqe_poll		= OFF;
	user_param->tph_mem_type	= -1;
	user_param->cpu_id		= -1;
	user_param->processing_hints			= -1;
	user_param->dynamic_cqe_poll = ON;
	user_param->data_validation = VALIDATION_NONE;
	user_param->data_validation_debug = OFF;
	memset(&user_param->dv_geom, 0, sizeof(user_param->dv_geom));
	user_param->dv_ring_chunks_required = 0;
	user_param->numa_node		= -1;
	user_param->disable_numa	= 0;
	CPU_ZERO(&user_param->cpu_affinity);
	user_param->validation_fill	= VALIDATION_FILL_NONE;
	user_param->data_start_value	= 0;
	user_param->dump_full_buffers	= false;
}

static int open_file_write(const char* file_path)
{
	int fd;

	fd = open(file_path, O_CREAT|O_RDWR|O_TRUNC|O_CLOEXEC,S_IRUSR|S_IWUSR);

	if (fd < 0)
		fprintf(stderr, "failed to open %s\n", file_path);

	return fd;
}

/******************************************************************************
 *
 ******************************************************************************/
static int ctx_chk_pkey_index(struct ibv_context *context,int pkey_idx)
{
	int idx = 0;
	struct ibv_device_attr attr;

	if (!ibv_query_device(context,&attr)) {
		//coverity[uninit_use]
		if (pkey_idx > attr.max_pkeys - 1) {
			printf(RESULT_LINE);
			fprintf(stderr," Specified PKey Index, %i, greater than allowed max, %i\n",pkey_idx,attr.max_pkeys - 1);
			fprintf(stderr," Changing to 0\n");
			idx = 0;
		} else
			idx = pkey_idx;
	} else {
		fprintf(stderr," Unable to validata PKey Index, changing to 0\n");
		idx = 0;
	}

	return idx;

}


/******************************************************************************
 *
 ******************************************************************************/
static void change_conn_type(int *cptr, VerbType verb, const char *optarg)
{
	if (*cptr == RawEth)
		return;

	if (strcmp(connStr[0], optarg)==0)
		*cptr = RC;

	else if (strcmp(connStr[1], optarg)==0) {
		*cptr = UC;
		if (verb == READ || verb == ATOMIC) {
			fprintf(stderr," UC connection not possible in READ/ATOMIC verbs\n");
			exit(1);
		}

	} else if (strcmp(connStr[2], optarg)==0)  {
		*cptr = UD;
		if (verb != SEND && verb != SEND_IMM) {
			fprintf(stderr," UD connection only possible in SEND verb\n");
			exit(1);
		}
	} else if(strcmp(connStr[3], optarg)==0) {
		*cptr = RawEth;

	} else if(strcmp(connStr[4], optarg)==0) {
		#ifdef HAVE_XRCD
		*cptr = XRC;
		#else
		fprintf(stderr," XRC not detected in libibverbs\n");
		exit(1);
		#endif
	} else if (strcmp(connStr[5], optarg)==0) {
		#ifdef HAVE_MLX5DV
		*cptr = DC;
		#else
		fprintf(stderr," DC not supported, mlx5dv.h is needed\n");
		exit(1);
		#endif
	} else if (strcmp(connStr[6], optarg) == 0) {
		#ifdef HAVE_SRD
		if (verb != SEND && verb != SEND_IMM && verb != READ && verb != WRITE && verb != WRITE_IMM) {
			fprintf(stderr, " SRD connection only possible in SEND/SEND_IMM/READ/WRITE/WRITE_IMM verbs\n");
			exit(1);
		}
		*cptr = SRD;
		#else
		fprintf(stderr, " SRD not detected in libibverbs\n");
		exit(1);
		#endif
	} else {
		fprintf(stderr, " Invalid Connection type. Please choose from {RC,UC,UD,XRC,DC,SRD}\n");
		exit(1);
	}
}

#ifdef HAVE_HNSDV
static void set_congest_type(int *cgtr, const char *optarg)
{
	if (strcmp(congestStr[0], optarg) == 0) {
		*cgtr = HNSDV_QP_CREATE_ENABLE_DCQCN;
	} else if (strcmp(congestStr[1], optarg) == 0) {
		*cgtr = HNSDV_QP_CREATE_ENABLE_LDCP;
	} else if (strcmp(congestStr[2], optarg) == 0) {
		*cgtr = HNSDV_QP_CREATE_ENABLE_HC3;
	} else if (strcmp(congestStr[3], optarg) == 0) {
		*cgtr = HNSDV_QP_CREATE_ENABLE_DIP;
	} else {
		fprintf(stderr, " Invalid congest type. Please choose from {DCQCN,LDCP,HC3,DIP}\n");
		exit(1);
	}
}
#endif

/******************************************************************************
 *
 ******************************************************************************/
int set_eth_mtu(struct perftest_parameters *user_param)
{
	if (user_param->mtu == 0) {
		user_param->mtu = 1518;
	}

	if(user_param->mtu >= MIN_MTU_RAW_ETERNET && user_param->mtu <= MAX_MTU_RAW_ETERNET) {
		user_param->curr_mtu = user_param->mtu;

	} else {

		fprintf(stderr," Invalid MTU - %d \n",user_param->mtu);
		fprintf(stderr," Please choose mtu form {64, 9600}\n");
		return -1;
	}

	return 0;
}

/******************************************************************************
 *
 ******************************************************************************/
void print_supported_ibv_rate_values()
{
	int i;
	for (i = 0; i < RATE_VALUES_COUNT; i++)
		printf("\t\t\t %s Gbps \t\t\n", RATE_VALUES[i].rate_gbps_str);
}

/******************************************************************************
 *
 ******************************************************************************/
int check_intense_polling(struct perftest_parameters *user_param){
	if (!user_param->use_cqe_poll &&
		user_param->num_of_qps > CQE_POLL_INTENSE_NUM_QPS_THRESHOLD &&
		user_param->size > CQE_POLL_INTENSE_MSG_SIZE_THRESHOLD) {
			return ON;
	}

	return OFF;
}

/******************************************************************************
 *
 ******************************************************************************/
int disable_mlx5_scatter_to_cqe() {
    const char *var_name = "MLX5_SCATTER_TO_CQE";
    const char *var_value = "0";

    if (setenv(var_name, var_value, 1)) {
		fprintf(stderr,"Failed to set environment variable\n");
		return FAILURE;
	}

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
void  get_gbps_str_by_ibv_rate(char *rate_input_value, int *rate)
{
	int i;
	for (i = 0; i < RATE_VALUES_COUNT; i++) {
		if (strcmp(rate_input_value, RATE_VALUES[i].rate_gbps_str) == 0) {
			*rate = (int)RATE_VALUES[i].rate_gbps_enum;
			return;
		}
	}
	printf("\x1b[31mThe input value for hw rate limit is not supported\x1b[0m\n");
	print_supported_ibv_rate_values();
}

/******************************************************************************
 *
 ******************************************************************************/

void flow_rules_force_dependecies(struct perftest_parameters *user_param)
{
	if (user_param->flows != DEF_FLOWS) {
		if (user_param->is_server_port == OFF) {
			fprintf(stderr, " Flows feature works with UDP/TCP packets only for now\n");
			exit(1);
		}
		if (user_param->test_type == ITERATIONS) {
			int min_iter_req = user_param->flows * user_param->flows_burst;
			if (user_param->iters / min_iter_req < 1) {
				fprintf(stderr, " Current iteration number will not complete full cycle on all flows, it need to be multiple of the product between flows and flows_burst\n");
				fprintf(stderr, " Set  N*%d Iterations \n", user_param->flows * user_param->flows_burst);
				exit(FAILURE);
			}
		}
		if (user_param->tst == FS_RATE) {
			fprintf(stderr, "FS rate test not requiring flows parameter\n");
			exit(FAILURE);
		}
		if (user_param->duplex) {
			fprintf(stderr, " Flows is currently designed to work with unidir tests only\n");
			exit(FAILURE);
		}
	} else {
		if (user_param->flows_burst  > 1) {
			fprintf(stderr, " Flows burst is designed to work with more then single flow\n");
			exit(FAILURE);
		}
	}
	return;
}

/******************************************************************************
 *
 ******************************************************************************/
static void force_dependecies(struct perftest_parameters *user_param)
{
	int rx_depth_rounded_up = 0;
	/*Additional configuration and assignments.*/
	if (user_param->verb == WRITE) {
		user_param->rx_depth = DEF_RX_RDMA;
	}

	if (user_param->test_method != RUN_INFINITELY && user_param->test_type == ITERATIONS) {
		if (user_param->tx_depth > user_param->iters) {
			user_param->tx_depth = user_param->iters;
		}

		if (has_recv_comp(user_param->verb) && user_param->rx_depth > user_param->iters) {
			user_param->rx_depth = user_param->iters;
		}

		if (user_param->connection_type == UD || user_param->connection_type == UC) {
			if (user_param->use_srq && user_param->iters <= MIN_SRQ_UD_RX_DEPTH) {
			        user_param->rx_depth = MIN_SRQ_UD_RX_DEPTH;
			}

			if (user_param->rx_depth == DEF_RX_SEND) {
				user_param->rx_depth = (user_param->iters < UC_MAX_RX) ? user_param->iters : UC_MAX_RX;
			}
		}
	}

	/* we disable cq_mod for large message size to prevent from incorrect BW calculation
	 *    (and also because it is not needed)
	 * we don't disable cq_mod for UD because it doesn't support large enough messages
	 * we don't disable cq_mod for RUN_ALL mode because we cannot change it in accordance to
	 *    message size during RUN_ALL run
	 * we don't disable cq_mod for use_event, because having a lot of processes with use_event leads
	 *     to bugs (probably due to issues with events processing, thus we have less events)
	 */
	if (user_param->size > MSG_SIZE_CQ_MOD_LIMIT &&
		user_param->connection_type != UD &&
		user_param->test_method != RUN_ALL &&
		!user_param->use_event)
	{
		if (!user_param->req_cq_mod) // user didn't request any cq_mod
		{
			user_param->cq_mod = DISABLED_CQ_MOD_VALUE;
		}
		else if (user_param->cq_mod > DISABLED_CQ_MOD_VALUE)
		{
			printf(RESULT_LINE);
			printf("Warning: Large message requested and CQ moderation enabled\n");
			printf("Warning: It can lead to inaccurate results\n");
		}
	}

	if (user_param->tst == LAT_BY_BW && user_param->rate_limit_type == DISABLE_RATE_LIMIT) {
		if (user_param->output == FULL_VERBOSITY)
			printf("rate_limit type is forced to SW.\n");
		user_param->rate_limit_type = SW_RATE_LIMIT;
	}

	if (user_param->cq_mod > user_param->tx_depth) {
		user_param->cq_mod = user_param->tx_depth;
	}

	if (user_param->verb == READ || user_param->verb == ATOMIC)
		user_param->inline_size = 0;

	if (user_param->test_method == RUN_ALL)
		user_param->size = MAX_SIZE;

	if (user_param->verb == ATOMIC && user_param->size != DEF_SIZE_ATOMIC) {
		printf(RESULT_LINE);
		printf("Message size cannot be changed for Atomic tests \n");
		exit (1);
	}

	if (user_param->use_srq && user_param->verb != SEND && user_param->verb != SEND_IMM) {
		printf(RESULT_LINE);
		printf(" Using SRQ only avavilible in SEND / SEND_IMM tests.\n");
		exit (1);
	}

	if (user_param->connectionless && (user_param->machine != SERVER ||
										!user_param->use_mcg ||
										user_param->tst != BW ||
										user_param->connection_type != UD ||
										user_param->test_method != RUN_INFINITELY)) {
		printf(RESULT_LINE);
		printf(" Using Connectionless server only avavilible in Multicast, UD BW with RUN INFINITELY tests.\n");
		exit (1);
	}

	if (user_param->data_validation_debug &&
	    !validation_is_async(user_param->data_validation)) {
		printf(RESULT_LINE);
		fprintf(stderr, " --data_validation_debug requires --data_validation=async\n");
		exit(1);
	}

	if (validation_is_async(user_param->data_validation)) {
		/* Host, CUDA and ROCm implement the WINDOW protocol. */
		if (user_param->memory_type != MEMORY_CUDA &&
		    user_param->memory_type != MEMORY_ROCM &&
		    user_param->memory_type != MEMORY_HOST) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation requires --use_cuda, --use_rocm or host memory\n");
			exit(1);
		}

		if (user_param->dualport == ON) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation does not support dual-port mode\n");
			exit(1);
		}

		if (user_param->inline_size_requested) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is incompatible with -I/--inline_size\n");
			exit(1);
		}

		if (user_param->memory_type == MEMORY_CUDA &&
		    user_param->cuda_mem_type == CUDA_MEM_MALLOC) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation does not support CUDA_MEM_MALLOC"
				" (--cuda_mem_type=4)\n");
			exit(1);
		}

		/* Require WRITE or READ verb */
		if (user_param->verb != WRITE && user_param->verb != READ) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is only supported with WRITE or READ verb\n");
			exit(1);
		}

		/* Set validation mode based on verb */
		user_param->validation_mode = (user_param->verb == READ) ?
			VALIDATION_MODE_READ : VALIDATION_MODE_WRITE;

		/* Require BW test type */
		if (user_param->tst != BW) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is only supported in bandwidth tests\n");
			exit(1);
		}

		/* Incompatible with post_list > 1 */
		if (user_param->post_list > 1) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is incompatible with --post_list > 1\n");
			exit(1);
		}

		/* Incompatible with run_infinitely */
		if (user_param->test_method == RUN_INFINITELY) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is incompatible with --run_infinitely\n");
			exit(1);
		}

		/* Require RC connection (RDMA atomics needed) */
		if (user_param->connection_type != RC) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation requires RC connection type\n");
			exit(1);
		}

		/* Incompatible with mr_per_qp */
		if (user_param->mr_per_qp) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is incompatible with --mr_per_qp\n");
			exit(1);
		}

		/* Incompatible with payload modification */
		if (user_param->has_payload_modification) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is incompatible with payload modification\n");
			exit(1);
		}

		/* Incompatible with run_all (-a) */
		if (user_param->test_method == RUN_ALL) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is incompatible with -a (run all sizes)\n");
			exit(1);
		}

		/* Incompatible with gpu_touch */
		if (user_param->gpu_touch != GPU_NO_TOUCH) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is incompatible with --gpu_touch\n");
			exit(1);
		}

		/* Incompatible with null_mr */
		if (user_param->use_null_mr) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation is incompatible with --use-null-mr\n");
			exit(1);
		}

		if (user_param->test_type == ITERATIONS && user_param->iters < 32) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation requires iterations >= 32 (use -n)\n");
			exit(1);
                }

		/* Require tx_depth >= 32 */
		if (user_param->tx_depth < 32) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation requires tx_depth >= 32 (use -t)\n");
			exit(1);
		}

		if (validation_derive_geometry(&user_param->dv_geom,
					       (uint64_t)user_param->size,
					       (uint32_t)user_param->tx_depth,
					       (uint32_t)user_param->num_of_qps,
					       user_param->verb == READ) != 0) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation cannot build a validation geometry"
				" for -s %lu -t %d -q %d\n",
				(unsigned long)user_param->size,
				user_param->tx_depth, user_param->num_of_qps);
			exit(1);
		}

		/* Only a full chunk is marked, so a shorter run verifies nothing */
		if (user_param->test_type == ITERATIONS &&
		    user_param->iters < user_param->dv_geom.ops_per_chunk) {
			printf(RESULT_LINE);
			fprintf(stderr, " --data_validation requires iterations >= %u"
				" for these -s / -t (use -n)\n",
				user_param->dv_geom.ops_per_chunk);
			exit(1);
		}
		user_param->dv_ring_chunks_required =
			user_param->dv_geom.chunks_per_qp;
	}

	/* XRC Part */
	if (user_param->connection_type == XRC) {
		if (user_param->work_rdma_cm == ON) {
			printf(RESULT_LINE);
			fprintf(stderr," XRC does not support RDMA_CM\n");
			exit(1);
		}
		user_param->use_xrc = ON;
		user_param->use_srq = ON;
	}

	if (user_param->connection_type == DC && !user_param->use_srq)
		user_param->use_srq = ON;

	/* For DC, SRQ max_wr is set to rx_depth. If num_of_qps > rx_depth,
	 * there won't be enough receive WRs for all DCTs, causing backpressure.
	 * Automatically adjust rx_depth to avoid this issue.
	 */
	if (user_param->connection_type == DC && user_param->rx_depth < user_param->num_of_qps)
		user_param->rx_depth = user_param->num_of_qps;

	if (user_param->use_srq
	    && (user_param->verb == SEND || user_param->verb == SEND_IMM)
	    && (user_param->num_of_qps > user_param->rx_depth)) {
		printf(RESULT_LINE);
		printf(" Using SRQ depth should be greater than number of QPs.\n");
		exit (1);
	}

#ifdef HAVE_AES_XTS
	switch (user_param->aes_block_size)
	{
		case AES_XTS_BLOCK_SIZE_520:
			user_param->aes_block_size = MLX5DV_BLOCK_SIZE_520;
			break;

		case AES_XTS_BLOCK_SIZE_4048:
			user_param->aes_block_size = MLX5DV_BLOCK_SIZE_4048;
			break;

		case AES_XTS_BLOCK_SIZE_4096:
			user_param->aes_block_size = MLX5DV_BLOCK_SIZE_4096;
			break;

		case AES_XTS_BLOCK_SIZE_4160:
			user_param->aes_block_size = MLX5DV_BLOCK_SIZE_4160;
			break;

		default:
			user_param->aes_block_size = MLX5DV_BLOCK_SIZE_512;
			break;
	}
#endif

#ifdef HAVE_SIG_OFFLOAD
	if (user_param->sig_offload) {
		if (user_param->connection_type != RC) {
			printf(RESULT_LINE);
			fprintf(stderr, " Signature offload supported only on RC\n");
			exit(1);
		}

		if (user_param->size % 512 != 0) {
			printf(RESULT_LINE);
			printf(" Signature offload requires message size to be a multiple of 512 bytes.\n");
			exit (1);
		}
	}
#endif

	if (user_param->dualport == ON) {

		user_param->num_of_qps *= 2;
		if (user_param->tst != BW) {
			printf(" Dual-port mode only supports BW tests.\n");
			exit (1);
		}

		if (user_param->connection_type == RawEth) {
			printf(RESULT_LINE);
			fprintf(stderr, " Dual-port mode is not supported for Raw Ethernet BW tests\n");
			exit(1);
		}

		if (user_param->use_mcg){
			printf(" Dual-port mode not supported in multicast feature\n");
			exit (1);
		}
		if (user_param->link_type != LINK_UNSPEC)
			user_param->link_type2 = user_param->link_type;
	}

	if (user_param->post_list > 1) {
		if (user_param->tst == BW || user_param->tst == LAT_BY_BW)
		{
			if (user_param->test_type == ITERATIONS && (user_param->iters % user_param->post_list) != 0) {
				printf(RESULT_LINE);
				fprintf(stderr, "Number of iterations must be a multiple of post list size\n");
				exit(1);
			}
			if ((user_param->machine == CLIENT || user_param->duplex) &&
			    user_param->post_list > user_param->tx_depth) {
				printf(RESULT_LINE);
				fprintf(stderr, "Post list size (%d) must not be larger than TX depth (%d)\n",
					user_param->post_list, user_param->tx_depth);
				exit(1);
			}
			if (!user_param->req_cq_mod)
			{
				user_param->cq_mod = user_param->post_list;
				printf(RESULT_LINE);
				printf("Post List requested - CQ moderation will be the size of the post list\n");
			}
			else if ((user_param->post_list % user_param->cq_mod) != 0)
			{
				printf(RESULT_LINE);
				fprintf(stderr, "Post list size must be a multiple of CQ moderation\n");
				exit(1);
			}
		}
		else
		{
			printf(RESULT_LINE);
			fprintf(stderr, "Post list is supported in BW tests only\n");
			exit(1);
		}
	}
	if (user_param->recv_post_list > 1) {
		if (user_param->tst == BW || user_param->tst == LAT_BY_BW) {
			if (user_param->test_type == ITERATIONS && (user_param->iters % user_param->recv_post_list) != 0) {
				printf(RESULT_LINE);
				fprintf(stderr, "Number of iterations must be a multiple of receive post list size\n");
				exit(1);
			}
		}
		else
		{
			printf(RESULT_LINE);
			fprintf(stderr, "Receive post list is supported in BW tests only\n");
			exit(1);
		}
	}

	if (user_param->test_type==DURATION) {

		/* When working with Duration, iters=0 helps us to satisfy loop cond. in run_iter_bw.
		We also use it for "global" counter of packets.
		*/
		user_param->iters = 0;
		if (user_param->noPeak == OFF && user_param->tst == BW)
			printf(" WARNING: BW peak won't be measured in this run.\n");
		user_param->noPeak = ON;

		if (user_param->use_event) {
			printf(RESULT_LINE);
			fprintf(stderr,"Duration mode doesn't work with events.\n");
			exit(1);
		}

		if (user_param->test_method == RUN_ALL) {
			printf(RESULT_LINE);
			fprintf(stderr, "Duration mode currently doesn't support running on all sizes.\n");
			exit(1);
		}
		if (user_param->cpu_util) {
			user_param->cpu_util_data.enable = 1;
		}
	}

	if ( (user_param->test_type != DURATION) && user_param->cpu_util ) {
		printf(RESULT_LINE);
		fprintf(stderr, " CPU Utilization works only with Duration mode.\n");
	}

	if (user_param->connection_type == RawEth) {
		user_param->use_old_post_send = 1;
		if (user_param->test_method == RUN_ALL)
		{
			fprintf(stderr, "Raw Ethernet tests do not support -a / --all flag.\n");
			exit(1);
		}

		if (user_param->use_rdma_cm == ON || user_param->work_rdma_cm == ON) {
			fprintf(stderr," RDMA CM isn't supported for Raw Ethernet tests\n");
			exit(1);
		}

		if (user_param->use_gid_user) {
			fprintf(stderr," GID index isn't supported for Raw Ethernet tests\n");
			exit(1);
		}

		if (user_param->tst == BW && user_param->use_srq) {
			fprintf(stderr," Shared Receive Queues aren't supported for Raw Ethernet BW tests\n");
			exit(1);
		}

		if (user_param->memory_type == MEMORY_MMAP) {
			fprintf(stderr," mmaped files aren't supported for Raw Ethernet tests\n");
			exit(1);
		}

		if(user_param->machine == UNCHOSEN) {
			printf(RESULT_LINE);
			fprintf(stderr," Invalid Command line.\n you must choose test side --client or --server\n");
			exit(1);
		}

		/* Verify the packet */
		if(user_param->is_source_mac == OFF) {
			printf(RESULT_LINE);
			fprintf(stderr," Invalid Command line.\n you must enter source mac by this format -B XX:XX:XX:XX:XX:XX\n");
			exit(1);
		}

		if(user_param->is_dest_mac == OFF && (user_param->tst == LAT || (user_param->machine == CLIENT && !user_param->raw_mcast))) {
			printf(RESULT_LINE);
			fprintf(stderr," Invalid Command line.\n you must enter dest mac by this format -E XX:XX:XX:XX:XX:XX\n");
			exit(1);
		}

		if((user_param->is_server_port == ON && user_param->is_client_port == OFF) || (user_param->is_server_port == OFF && user_param->is_client_port == ON)) {
			printf(RESULT_LINE);
			fprintf(stderr," Invalid Command line.\n if you would like to send UDP header,\n you must enter server&client port --server_port X --client_port X\n");
			exit(1);
		}

		if ((user_param->is_server_port == ON) && (user_param->is_server_ip == OFF || user_param->is_client_ip == OFF)) {
			printf(RESULT_LINE);
			fprintf(stderr," Invalid Command line.\nPlease provide source_ip and/or dest_ip when using UDP\n");
			exit(1);
		}
		/* UDP packet is ok by now. check tcp flag */
		if (user_param->tcp == ON && user_param->is_server_port == OFF) {
			printf(RESULT_LINE);
			fprintf(stderr,"Invalid Command line.\nPlease provide UDP information (IP & UDP Port src/dest) in order to use TCP\n");
			exit(1);
		}

		/* Mac forwarding dependencies */
		if (user_param->duplex == OFF && user_param->mac_fwd == ON) {
			printf("mac_fwd should run in duplex mode only. changing to duplex mode.\n");
			user_param->duplex = ON;
		}
		if (user_param->mac_fwd == ON && user_param->cq_mod >= user_param->rx_depth) {
			fprintf(stderr," CQ moderation can't be grater than rx depth.\n");
			user_param->cq_mod = user_param->rx_depth < user_param->tx_depth ? user_param->rx_depth : user_param->tx_depth;
			fprintf(stderr," Changing CQ moderation to min( rx depth , tx depth) = %d.\n",user_param->cq_mod);
		}

		if (user_param->tst == BW && user_param->mac_fwd == ON && user_param->num_of_qps > 1) {
			printf(RESULT_LINE);
			fprintf(stderr, " MAC forwarding supports a single QP only (got %d QPs).\n", user_param->num_of_qps);
			fprintf(stderr, " Every frame is received once, by the QP that owns its flow, and sending it\n"
					" from the other QPs would need received buffers handed across QPs,\n"
					" which is not implemented. Use -q 1.\n");
			exit(1);
		}

		if (user_param->tst == BW && user_param->use_sniffer && user_param->use_promiscuous) {
			printf(RESULT_LINE);
			fprintf(stderr, " --sniffer and --promiscuous can't be combined: the sniffer rule already receives all traffic of the port\n");
			exit(1);
		}

		if (user_param->tst == BW && user_param->raw_mcast &&
		    (user_param->use_sniffer || user_param->use_promiscuous)) {
			printf(RESULT_LINE);
			fprintf(stderr, " --raw_mcast can't be combined with --promiscuous or --sniffer\n");
			exit(1);
		}

		if (user_param->raw_mcast && user_param->duplex) {
			fprintf(stderr, " Multicast feature works on unidirectional traffic only\n");
			exit(1);
		}

		flow_rules_force_dependecies(user_param);
	}

	if (user_param->use_mcg &&  user_param->gid_index == -1) {
		user_param->gid_index = 0;
	}

	if (user_param->work_rdma_cm) {

		if (user_param->connection_type == UC) {
			printf(RESULT_LINE);
			printf(" UC is not supported in librdmacm\n");
			exit(1);
		}

		if (user_param->use_mcg) {
			printf(RESULT_LINE);
			printf(" Perftest still doesn't support Multicast with rdma_cm\n");
			exit(1);
		}

		if (user_param->dualport) {
			printf(RESULT_LINE);
			printf(" Perftest still doesn't support Dual Port with rdma_cm\n");
			exit(1);
		}

		user_param->use_rdma_cm = ON;

	} else if (user_param->tos != DEF_TOS && user_param->connection_type != RawEth) {
		fprintf(stdout," TOS only valid for rdma_cm based QP and RawEth QP \n");
		exit(1);
	}

	if (user_param->hop_limit != DEF_HOP_LIMIT && user_param->connection_type != RawEth) {
		fprintf(stdout," Hop limit only valid for RawEth QP \n");
		exit(1);
	}

	if (user_param->use_mcg) {

		if (user_param->connection_type != UD)
			user_param->connection_type = UD;

		if (user_param->duplex) {
			fprintf(stdout,"Bidirectional mode not supported in multicast\n");
			exit (1);
		}

		if (user_param->num_of_qps > 1) {
			fprintf(stdout,"Only 1 QP supported in multicast\n");
			exit(1);
		}
	}

	if (has_recv_comp(user_param->verb)
		&& user_param->tst == BW && user_param->machine == SERVER && !user_param->duplex ) {
		if (user_param->noPeak == OFF)
			printf(" WARNING: BW peak won't be measured in this run.\n");
		user_param->noPeak = ON;
	}

	/* Run infinitely dependencies */
	if (user_param->test_method == RUN_INFINITELY) {
		if (user_param->noPeak == OFF && user_param->tst == BW)
			printf(" WARNING: BW peak won't be measured in this run.\n");
		user_param->noPeak = ON;
		user_param->test_type = DURATION;
		if (user_param->use_event) {
			printf(RESULT_LINE);
			fprintf(stderr," run_infinitely does not support events feature yet.\n");
			exit(1);
		}

		if (user_param->tst == LAT &&
		    user_param->verb != WRITE && user_param->verb != WRITE_IMM) {
			printf(RESULT_LINE);
			fprintf(stderr," run_infinitely exists only in BW and write latency tests for now.\n");
			exit(1);

		}

		/* A latency run never ends, so there is no single result for the
		 * report file to hold. */
		if (user_param->tst == LAT && user_param->out_json) {
			printf(RESULT_LINE);
			fprintf(stderr," run_infinitely latency reports to stdout only, --out_json is not supported\n");
			exit(1);
		}

		if (user_param->duplex && has_recv_comp(user_param->verb)) {
			printf(RESULT_LINE);
			fprintf(stderr," run_infinitely mode is not supported in SEND, SEND_IMM or WRITE_IMM "
					"Bidirectional BW test\n");
			exit(1);
		}
		if (user_param->rate_limit_type != DISABLE_RATE_LIMIT) {
			printf(RESULT_LINE);
			fprintf(stderr," run_infinitely does not support rate limit feature yet\n");
			exit(1);
		}

		/* Measuring the CPU clock adds overhead: do it at setup, not mid-run where it disturbs traffic. */
		get_cpu_mhz(user_param->cpu_freq_f);
	}

	if (!user_param->use_old_post_send)
	{
		#ifndef HAVE_IBV_WR_API
		printf(RESULT_LINE);
		fprintf(stderr, " new post send flow is not supported, falling back to ibv_post_send\n");
		user_param->use_old_post_send = 1;
		#endif
	}

	if (user_param->connection_type == DC)
	{
		if (user_param->use_old_post_send)
		{
			printf(RESULT_LINE);
			fprintf(stderr, " DC does not support old post send flow\n");
			exit(1);
		}
		if (user_param->work_rdma_cm == ON)
		{
			printf(RESULT_LINE);
			fprintf(stderr, " DC does not support RDMA_CM\n");
			exit(1);
		}
	}

	if(user_param->log_dci_streams) {
		#ifdef HAVE_DCS
		if(user_param->connection_type != DC) {
			printf(RESULT_LINE);
			fprintf(stderr," log_dci_streams supported only on DC\n");
			exit(1);
		}
		#else
		printf(RESULT_LINE);
		fprintf(stderr," log_dci_streams not supported\n");
		exit(1);
		#endif
	}
	if(user_param->log_active_dci_streams > 0){
		#ifdef HAVE_DCS
		if(user_param->connection_type != DC){
			printf(RESULT_LINE);
			fprintf(stderr," log_active_dci_streams supported only on DC\n");
			exit(1);
		}
		if(user_param->log_dci_streams == 0){
			printf(RESULT_LINE);
			fprintf(stderr," log_dci_streams must be greater than 0\n");
			exit(1);
		}
		#else
		printf(RESULT_LINE);
		fprintf(stderr," log_active_dci_streams not supported\n");
		exit(1);
		#endif
	}
	if(user_param->aes_xts) {
		#ifdef HAVE_AES_XTS
		if(user_param->connection_type != RC) {
			printf(RESULT_LINE);
			fprintf(stderr," aes_xts supported only on RC\n");
			exit(1);
		}
		if(user_param->kek_path == NULL) {
			printf(RESULT_LINE);
			fprintf(stderr," Please provide key encryption key file path\n");
			exit(1);
		}
		if(user_param->data_enc_key_app_path == NULL) {
			printf(RESULT_LINE);
			fprintf(stderr," Please provide data encryption key app path\n");
			exit(1);
		}
		if(user_param->credentials_path == NULL) {
			printf(RESULT_LINE);
			fprintf(stderr," Please provide credentials file path\n");
			exit(1);
		}
		if(user_param->use_old_post_send) {
			printf(RESULT_LINE);
			fprintf(stderr," aes_xts doesn't support old post send\n");
			exit(1);
		}
		if(user_param->work_rdma_cm) {
			printf(RESULT_LINE);
			fprintf(stderr," rdma_cm doesn't support aes_xts\n");
			exit(1);
		}
		if(user_param->tst == LAT && (user_param->verb == WRITE || user_param->verb == WRITE_IMM)) {
			printf(RESULT_LINE);
			fprintf(stderr," aes_xts isn't supported on write_lat\n");
			exit(1);
		}
		if((int)user_param->size <= user_param->inline_size) {
			printf(RESULT_LINE);
			fprintf(stderr," aes_xts doesn't support Inline messages\n");
			exit(1);
		}
		if(user_param->sig_offload) {
			printf(RESULT_LINE);
			fprintf(stderr," aes_xts cannot be used with signature offload\n");
			exit(1);
		}
		#else
		printf(RESULT_LINE);
		fprintf(stderr," aes_xts not supported\n");
		exit(1);
		#endif
	}
	else {
		if(user_param->encrypt_on_tx) {
			printf(RESULT_LINE);
			fprintf(stderr," encrypt_on_tx supported only when enc/dec traffic\n");
			exit(1);
		}
		if(user_param->sig_before) {
			printf(RESULT_LINE);
			fprintf(stderr," sig_before supported only when enc/dec traffic\n");
			exit(1);
		}
		if(user_param->credentials_path){
			printf(RESULT_LINE);
			fprintf(stderr," giving credentials path supported only with enc/dec traffic\n");
			exit(1);
		}
		if(user_param->kek_path){
			printf(RESULT_LINE);
			fprintf(stderr," giving kek path supported only with enc/dec traffic\n");
			exit(1);
		}
		if(user_param->data_enc_key_app_path){
			printf(RESULT_LINE);
			fprintf(stderr," giving kek path supported only with enc/dec traffic\n");
			exit(1);
		}
	}

	if (user_param->connection_type == SRD) {
		if (user_param->work_rdma_cm == ON) {
			printf(RESULT_LINE);
			fprintf(stderr, " SRD does not support RDMA_CM\n");
			exit(1);
		}
#ifndef HAVE_SRD_QP_SL
		if (user_param->sl != DEF_SL) {
			printf(RESULT_LINE);
			fprintf(stderr, " SRD does not support non-default SL\n");
			exit(1);
		}
#endif
		user_param->cq_mod = 1;
	}

	if (user_param->use_unsolicited_write) {
		if (user_param->connection_type != SRD) {
			printf(RESULT_LINE);
			fprintf(stderr, " Unsolicited write receive is supported only for SRD\n");
			exit(1);
		}
		if (user_param->verb != WRITE_IMM) {
			printf(RESULT_LINE);
			fprintf(stderr, " Unsolicited write receive can only be used with write-with-immediate\n");
			exit(1);
		}
	}

	if (user_param->use_event == ON && user_param->verb == WRITE) {
		printf(RESULT_LINE);
		fprintf(stderr," Events feature not available on WRITE verb\n");
		exit(1);
	}

	if ((user_param->use_srq && (user_param->tst == LAT || user_param->machine == SERVER || user_param->duplex == ON)) || user_param->use_xrc)
		user_param->srq_exists = 1;

	if (user_param->burst_size > 0) {
		if (user_param->rate_limit_type == DISABLE_RATE_LIMIT && user_param->tst != LAT_BY_BW ) {
			printf(RESULT_LINE);
			fprintf(stderr," Can't enable burst mode when rate limiter is off\n");
			exit(1);
		}
	}

	if (user_param->burst_size <= 0) {
		if (user_param->rate_limit_type == SW_RATE_LIMIT)
			fprintf(stderr," Setting burst size to tx depth = %d\n", user_param->tx_depth);

		if (user_param->rate_limit_type != PP_RATE_LIMIT)
			user_param->burst_size = user_param->tx_depth;
	}

	if (user_param->typical_pkt_size &&
	    user_param->rate_limit_type != PP_RATE_LIMIT){
		printf(RESULT_LINE);
		fprintf(stderr," Typical packet size only supports PP rate limiter\n");
		exit(1);
	}

	if (user_param->rate_limit_type == SW_RATE_LIMIT) {
		if (user_param->tst != BW || user_param->verb == ATOMIC
		    || ((user_param->verb == SEND || user_param->verb == SEND_IMM) && user_param->duplex)) {
			printf(RESULT_LINE);
			fprintf(stderr,"SW Rate limiter cann't be executed on non-BW, ATOMIC or bidirectional SEND / SEND_IMM tests\n");
			exit(1);
		}
	} else if (user_param->rate_limit_type == HW_RATE_LIMIT) {
		if (user_param->use_rdma_cm == ON || user_param->work_rdma_cm == ON) {
			fprintf(stderr," HW rate limit isn't supported yet with rdma_cm scenarios\n");
			exit(1);
		}
		double rate_limit_gbps = 0;
		switch (user_param->rate_units) {
			case MEGA_BYTE_PS:
				rate_limit_gbps =((double)(((user_param->rate_limit)*8*1024*1024) / 1000000000));
				break;
			case GIGA_BIT_PS:
				rate_limit_gbps = user_param->rate_limit;
				break;
			case PACKET_PS:
				printf(RESULT_LINE);
				fprintf(stderr, " Failed: pps rate limit units is not supported when setting HW rate limit\n");
				exit(1);
			default:
				printf(RESULT_LINE);
				fprintf(stderr, " Failed: Unknown rate limit units\n");
				exit(1);
		}
		if (rate_limit_gbps > 0) {
			int rate_index_to_set = -1;
			get_gbps_str_by_ibv_rate(user_param->rate_limit_str, &rate_index_to_set);
			if (rate_index_to_set == -1) {
				printf(RESULT_LINE);
				fprintf(stderr, " Failed: Unknown rate limit value\n");
				exit(1);
			}
			user_param->valid_hw_rate_limit_index = rate_index_to_set;
		}
	} else if (user_param->rate_limit_type == PP_RATE_LIMIT) {
		if (user_param->rate_limit < 0) {
			fprintf(stderr," Must specify a rate limit when using Packet Pacing.\n Please add --rate_limit=<limit>.\n");
			exit(1);
		}
		if (user_param->connection_type != RawEth) {
			fprintf(stderr,"Packet Pacing is only supported for Raw Ethernet.\n");
			exit(1);
		}

		if (user_param->rate_units != MEGA_BYTE_PS) {
			fprintf(stderr,"Packet Pacing only supports MEGA_BYTE_PS.\n");
			exit(1);
		}

		user_param->rate_limit = user_param->rate_limit * 8 * 1024;
	}

	if (user_param->tst == LAT_BY_BW) {
		if ( user_param->test_type == DURATION) {
			fprintf(stderr, "Latency under load test is currently support iteration mode only.\n");
			exit(1);
		}
		if (user_param->num_of_qps > 1) {
			fprintf(stderr, "Multi QP is not supported in LAT under load test\n");
			exit(1);
		}
		if (user_param->duplex) {
			fprintf(stderr, "Bi-Dir is not supported in LAT under load test\n");
			exit(1);
		}
		if(user_param->output != FULL_VERBOSITY && user_param->output != OUTPUT_LAT) {
			printf(RESULT_LINE);
			fprintf(stderr," Output verbosity level for BW can be latency\n");
			exit(1);
		}
	}

	if (user_param->output != FULL_VERBOSITY) {
		if (user_param->tst == BW && !(user_param->output == OUTPUT_BW || user_param->output == OUTPUT_MR)) {
			printf(RESULT_LINE);
			fprintf(stderr," Output verbosity level for BW can be: bandwidth, message_rate\n");
			exit(1);
		}

		if (user_param->tst == LAT && !(user_param->output == OUTPUT_LAT)) {
			printf(RESULT_LINE);
			fprintf(stderr," Output verbosity level for LAT can be: latency\n");
			exit(1);
		}
	}

	if ( (user_param->latency_gap > 0) && user_param->tst != LAT ) {
		printf(RESULT_LINE);
		fprintf(stderr," Latency gap feature is only for latency tests\n");
		exit(1);
	}

	if ( user_param->test_type == DURATION && user_param->margin == DEF_INIT_MARGIN) {
		user_param->margin = user_param->duration / 4;
	}

	if (user_param->qp_histogram) {
		cpu_set_t allowed_cpus;
		long online_cpus = sysconf(_SC_NPROCESSORS_ONLN);
		long long sample_ms =
			(long long)(user_param->duration - 2 *
				user_param->margin) * 1000;

		if (user_param->tst != BW ||
		    user_param->test_type != DURATION ||
		    user_param->test_method != RUN_REGULAR) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram is supported only by "
				"regular Duration bandwidth tests\n");
			exit(1);
		}
		if (user_param->connection_type == RawEth ||
		    user_param->connection_type == DC ||
		    user_param->connection_type == XRC || user_param->use_xrc) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram does not support Raw "
				"Ethernet, DC, or XRC\n");
			exit(1);
		}
		if (user_param->data_validation) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram does not support data "
				"validation\n");
			exit(1);
		}
		if (user_param->use_event) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram currently supports "
				"polling mode only\n");
			exit(1);
		}
		if (user_param->qp_histogram_interval_ms <
		    MIN_QP_HISTOGRAM_INTERVAL_MS) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram interval must be at "
				"least %d ms\n",
				MIN_QP_HISTOGRAM_INTERVAL_MS);
			exit(1);
		}
		if (sample_ms <= 0 ||
		    user_param->qp_histogram_interval_ms >
			(unsigned long long)sample_ms) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram interval must fit in the "
				"sampled Duration window (%lld ms)\n",
				sample_ms);
			exit(1);
		}
		if (user_param->qp_histogram_core >= 0 &&
		    (online_cpus <= 0 || user_param->qp_histogram_core >=
			online_cpus)) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram CPU %d is outside the "
				"online CPU range\n",
				user_param->qp_histogram_core);
			exit(1);
		}
		if (user_param->qp_histogram_core >= 0 &&
		    (sched_getaffinity(0, sizeof(allowed_cpus),
			&allowed_cpus) ||
		     !CPU_ISSET(user_param->qp_histogram_core,
			&allowed_cpus))) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram CPU %d is not allowed "
				"for this process\n",
				user_param->qp_histogram_core);
			exit(1);
		}
		if (user_param->qp_histogram_file && user_param->out_json &&
		    user_param->out_json_file_name &&
		    !strcmp(user_param->qp_histogram_file,
			    user_param->out_json_file_name)) {
			printf(RESULT_LINE);
			fprintf(stderr, "QP histogram and regular JSON output "
				"must use different files\n");
			exit(1);
		}
	}

	if (user_param->use_null_mr && !(user_param->verb == WRITE || user_param->verb == WRITE_IMM || user_param->verb == READ)) {
		printf(RESULT_LINE);
		fprintf(stderr, "Perftest supports using a null memory region with write/read verbs only\n");
		exit(1);
	}

	if (user_param->use_mr_iova) {
		#if !defined(HAVE_REG_MR_IOVA) && !defined(HAVE_REG_MR_EX)
		printf(RESULT_LINE);
		fprintf(stderr, "--mr_iova requires IOVA MR registration support in libibverbs\n");
		exit(1);
		#endif
		if (user_param->connection_type == RawEth || user_param->mac_fwd == ON ||
		    user_param->memory_type == MEMORY_DM || user_param->use_null_mr ||
		    user_param->use_cc_unprotected || user_param->aes_xts || user_param->sig_offload) {
			printf(RESULT_LINE);
			fprintf(stderr, "--mr_iova isn't supported with raw ethernet, mac_fwd, device memory, null MR, "
				"cc_unprotected, aes_xts or signature offload\n");
			exit(1);
		}
		if (user_param->inline_size > 0 && user_param->inline_size != DEF_INLINE) {
			printf(RESULT_LINE);
			fprintf(stderr, "--mr_iova doesn't support inline messages\n");
			exit(1);
		}
	}

	if ((user_param->memory_type == MEMORY_CUDA || user_param->memory_type == MEMORY_MUSA || user_param->memory_type == MEMORY_ZE) &&
	    user_param->tst == LAT && user_param->verb == WRITE) {
		printf(RESULT_LINE);
		fprintf(stderr, "Perftest doesn't support device memory latency test with write (without immediate) verb; use --write_with_imm\n");
		exit(1);
	}

	/* Scatter2CQE makes the provider memcpy() small receives to the SGE address,
	 * which is not CPU accessible for device memory, or a plain IOVA with --mr_iova.
	 */
	if ((user_param->memory_type == MEMORY_CUDA || user_param->memory_type == MEMORY_MUSA || user_param->memory_type == MEMORY_MLU || user_param->memory_type == MEMORY_ZE ||
	     user_param->memory_type == MEMORY_DM || user_param->use_mr_iova) &&
	    (user_param->verb == SEND || user_param->verb == SEND_IMM) &&
	    (user_param->size <= 64 || user_param->test_method == RUN_ALL)) {
		printf(RESULT_LINE);
		printf("Scatter2CQE (size <= 64) is not supported with device memory or --mr_iova send tests: setting MLX5_SCATTER_TO_CQE=0\n");
		if (disable_mlx5_scatter_to_cqe())
			exit(1);
	}

	if ((user_param->memory_type == MEMORY_CUDA || user_param->memory_type == MEMORY_MUSA || user_param->memory_type == MEMORY_ZE) &&
	    (int)user_param->size <= user_param->inline_size) {
		printf(RESULT_LINE);
		fprintf(stderr,"Perftest doesn't support device memory tests with inline messages\n");
		exit(1);
	}

	if (user_param->memory_type == MEMORY_SUPA && user_param->tst == LAT && user_param->verb == WRITE) {
		printf(RESULT_LINE);
		fprintf(stderr,"Perftest doesn't support SUPA latency test with write (without immediate) verb\n");
		exit(1);
	}

	if (user_param->memory_type == MEMORY_SUPA && (int)user_param->size <= user_param->inline_size) {
		printf(RESULT_LINE);
		fprintf(stderr,"Perftest doesn't support SUPA tests with inline messages\n");
		exit(1);
	}

	if (user_param->memory_type == MEMORY_MLU && user_param->tst == LAT && user_param->verb == WRITE ) {
		printf(RESULT_LINE);
		fprintf(stderr,"Perftest doesn't support MLU latency test with write (without immediate) verb; use --write_with_imm\n");
		exit(1);
	}

	if (user_param->memory_type == MEMORY_MLU && (int)user_param->size <= user_param->inline_size) {
		printf(RESULT_LINE);
		fprintf(stderr,"Perftest doesn't support MLU tests with inline messages\n");
		exit(1);
	}

	if (user_param->memory_type == MEMORY_DM && user_param->tst == LAT && (user_param->verb == WRITE || user_param->verb == WRITE_IMM)) {
		printf(RESULT_LINE);
		fprintf(stderr,"Perftest doesn't support device memory latency test with write verb\n");
		exit(1);
	}

	#ifdef HAVE_CC_UNPROTECTED_ALLOC
	if (user_param->use_cc_unprotected) {
		if (user_param->use_odp) {
			printf(RESULT_LINE);
			fprintf(stderr, "CC unprotected memory cannot be used with ODP\n");
			exit(1);
		}

		if (user_param->use_rdma_cm == ON || user_param->work_rdma_cm == ON) {
			printf(RESULT_LINE);
			fprintf(stderr, "CC unprotected memory cannot be used with RDMA CM\n");
			exit(1);
		}
		if (user_param->memory_type != MEMORY_HOST) {
			printf(RESULT_LINE);
			fprintf(stderr, "CC unprotected memory requires host memory\n");
			exit(1);
		}
		if (user_param->data_validation) {
			printf(RESULT_LINE);
			fprintf(stderr, "CC unprotected memory cannot be used with data validation\n");
			exit(1);
		}
		if (user_param->use_hugepages) {
			printf(RESULT_LINE);
			fprintf(stderr, "CC unprotected memory cannot be used with hugepages\n");
			exit(1);
		}
	}
	#endif

	if (user_param->use_data_direct) {
		user_param->use_cuda_pcie_mapping = 1;
	}

	if ( (user_param->connection_type == UD) && (user_param->inline_size > MAX_INLINE_UD) ) {
		printf(RESULT_LINE);
		fprintf(stderr, "Setting inline size to %d (Max inline size in UD)\n",MAX_INLINE_UD);
		user_param->inline_size = MAX_INLINE_UD;
	}

	if (user_param->report_per_port && (user_param->test_type != DURATION || !user_param->dualport)) {
		printf(RESULT_LINE);
		fprintf(stderr, "report per port feature work only with Duration and Dualport\n");
		exit(1);
	}

	/* WA for a bug when rx_depth is odd in SEND */
	if (has_recv_comp(user_param->verb) && (user_param->rx_depth % 2 == 1) && user_param->test_method == RUN_REGULAR) {
		user_param->rx_depth += 1;
		rx_depth_rounded_up = 1;
	}

	if (has_recv_comp(user_param->verb) &&
	    (user_param->machine == SERVER || user_param->duplex || user_param->tst == LAT)) {
		int rx_depth_per_qp = user_param->rx_depth;

		if (user_param->use_srq) {
			rx_depth_per_qp /= user_param->num_of_qps;
			/* The test programs double the QP count after parsing for these modes. */
			if ((user_param->use_xrc || user_param->connection_type == DC) &&
			    (user_param->duplex || user_param->tst == LAT))
				rx_depth_per_qp /= 2;
		}
		if (user_param->recv_post_list > rx_depth_per_qp) {
			printf(RESULT_LINE);
			fprintf(stderr, "Receive post list size (%d) must not be larger than RX depth per QP (%d)\n",
				user_param->recv_post_list, rx_depth_per_qp);
			exit(1);
		}
	}

	if (user_param->test_type == ITERATIONS && user_param->iters * user_param->num_of_qps > 10000000 &&
	    user_param->noPeak == OFF && user_param->tst == BW) {
		printf(" WARNING: BW peak won't be measured in this run.\n");
		user_param->noPeak = ON;
	}

	if (!(user_param->duration > 2*user_param->margin)) {
		printf(RESULT_LINE);
		fprintf(stderr, "please check that DURATION > 2*MARGIN\n");
		exit(1);
	}

	if((user_param->use_event == OFF) && user_param->use_eq_num == ON) {
		fprintf(stderr, " Events must be enabled to select a completion vector\n");
		exit(1);
	}

	user_param->fill_count = 0;
	if (user_param->test_type == ITERATIONS) {
		if (user_param->cq_mod >= user_param->tx_depth && user_param->iters % user_param->tx_depth) {
			user_param->fill_count = 1;
		} else if (user_param->cq_mod < user_param->tx_depth && user_param->iters % user_param->cq_mod) {
			user_param->fill_count = 1;
		}
	}

	#ifdef HAVE_HNSDV
	if (user_param->congest_type) {
		if (user_param->work_rdma_cm == ON)
		{
			printf(RESULT_LINE);
			fprintf(stderr, "rdma_cm does not support setting congest type.\n");
			exit(1);
		}

		if (user_param->connection_type == XRC || user_param->connection_type == UD) {
			printf(RESULT_LINE);
			fprintf(stdout, "XRC/UD does not support setting congest type.\n");
			exit(1);
		}
	}
	#endif

	/* Disable dynamic polling for small iteration counts, duplex send/write_with_imm, and all LAT tests */
	if ((user_param->test_type == ITERATIONS && user_param->iters < 3000) ||
	    (user_param->tst == BW && user_param->duplex &&
	     (user_param->verb == SEND || user_param->use_write_with_imm)) ||
	    (user_param->tst == LAT)) {
		printf("Disabling dynamic polling\n");
		user_param->dynamic_cqe_poll = OFF;
	}

	if (user_param->dynamic_cqe_poll == OFF && check_intense_polling(user_param)) {
		printf("Increasing CQE polling batch to %d\n", CTX_POLL_BATCH_INTENSE);
		user_param->cqe_poll = CTX_POLL_BATCH_INTENSE;
	}

	#ifdef HAVE_REG_MR_EX
	if (user_param->processing_hints != -1 && user_param->use_data_direct) {
		printf(RESULT_LINE);
		fprintf(stderr, " data direct is not supported with TPH\n");
		exit(1);
	}

	if (user_param->tph_mem_type != -1 && user_param->cpu_id == -1) {
		printf(RESULT_LINE);
		fprintf(stderr, " --tph_mem requires --cpu_id to be specified\n");
		exit(1);
	}

	if (user_param->cpu_id != -1 && user_param->tph_mem_type == -1) {
		printf(RESULT_LINE);
		fprintf(stderr, " --cpu_id requires --tph_mem to be specified\n");
		exit(1);
	}

	if ((user_param->tph_mem_type != -1 || user_param->cpu_id != -1) && user_param->processing_hints == -1) {
		printf(RESULT_LINE);
		fprintf(stderr, " --tph_mem and --cpu_id can only be used when --ph is specified\n");
		exit(1);
	}
	#endif

	if (user_param->numa_node != -1 && CPU_COUNT(&user_param->cpu_affinity) > 0) {
		printf(RESULT_LINE);
		fprintf(stderr, " --numa_node and --pin_cores cannot be used together\n");
		exit(1);
	}
	if (user_param->numa_node != -1 && user_param->disable_numa) {
		printf(RESULT_LINE);
		fprintf(stderr, " --numa_node and --disable_numa cannot be used together\n");
		exit(1);
	}

	/* --pin_cores and --numa_node are only supported for non-RawEth benchmarks */
	if (user_param->connection_type == RawEth) {
		if (CPU_COUNT(&user_param->cpu_affinity) > 0) {
			printf(RESULT_LINE);
			fprintf(stderr, " --pin_cores is not supported for raw Ethernet tests\n");
			exit(1);
		}
		if (user_param->numa_node != -1) {
			printf(RESULT_LINE);
			fprintf(stderr, " --numa_node is not supported for raw Ethernet tests\n");
			exit(1);
		}
	}

	if (user_param->validation_fill != VALIDATION_FILL_NONE &&
	    !validation_is_sync(user_param->data_validation)) {
		printf(RESULT_LINE);
		fprintf(stderr, " --data_validation_fill requires --data_validation=sync\n");
		exit(1);
	}

	if (validation_is_sync(user_param->data_validation)) {
		if (user_param->tst != BW || (user_param->verb != SEND_IMM && user_param->verb != WRITE_IMM)) {
			printf(RESULT_LINE);
			fprintf(stderr, " Synchronous data validation can only be used with send bw or write bw with immediate tests.\n");
			exit(1);
		}

		if (user_param->test_method == RUN_INFINITELY) {
			printf(RESULT_LINE);
			fprintf(stderr, " Synchronous data validation is not supported with --run_infinitely.\n");
			exit(1);
		}

		if (rx_depth_rounded_up && user_param->recv_post_list == user_param->rx_depth - 1) {
			printf(RESULT_LINE);
			fprintf(stderr, " Synchronous data validation needs an even receive depth: -r %d was rounded up to %d"
				" and no longer matches --recv_post_list.\n", user_param->rx_depth - 1, user_param->rx_depth);
			exit(1);
		}

		if (user_param->post_list != user_param->tx_depth || user_param->recv_post_list != user_param->rx_depth) {
			printf(RESULT_LINE);
			fprintf(stderr, " Invalid data validation qps configuration. Post list size should be equal to corresponding queue depth.\n");
			exit(1);
		}

		if (user_param->tx_depth > user_param->rx_depth) {
			printf(RESULT_LINE);
			fprintf(stderr, " Synchronous data validation needs the TX depth to be at most the RX depth.\n");
			exit(1);
		}

		if (user_param->validation_fill == VALIDATION_FILL_NONE) {
			printf(RESULT_LINE);
			fprintf(stderr, " Synchronous data validation requires --data_validation_fill=<random|serial|pattern>\n");
			exit(1);
		}

		if (user_param->memory_type != MEMORY_HOST) {
			printf(RESULT_LINE);
			fprintf(stderr, "Synchronous data validation is supported only for host memory.\n");
			exit(1);
		}

		if (user_param->duplex) {
			printf(RESULT_LINE);
			fprintf(stderr, "Bidirectional mode not supported in data validation.\n");
			exit(1);
		}

		if (user_param->has_payload_modification && user_param->validation_fill != VALIDATION_FILL_PATTERN) {
			printf(RESULT_LINE);
			fprintf(stderr, "Payload modification input is not supported with random or serial data validation.\n");
			exit(1);
		}

		if (user_param->mr_per_qp) {
			printf(RESULT_LINE);
			fprintf(stderr, "MR per QP is not supported in data validation.\n");
			exit(1);
		}

		if (user_param->validation_fill == VALIDATION_FILL_PATTERN && !user_param->has_payload_modification) {
			printf(RESULT_LINE);
			fprintf(stderr, "Payload modification input is required for pattern data validation.\n");
			exit(1);
		}
	}

	return;
}
/******************************************************************************
 *
 ******************************************************************************/
const char *transport_str(enum ibv_transport_type type)
{
	switch (type) {
		case IBV_TRANSPORT_IB:
			return "IB";
			break;
		case IBV_TRANSPORT_IWARP:
			return "IW";
			break;
		default:
			return "Unknown";
	}
}

/******************************************************************************
 * Try to map verbs' link layer types to a descriptive string or "Unknown"
 ******************************************************************************/
const char *link_layer_str(int8_t link_layer)
{
	switch (link_layer) {

		case IBV_LINK_LAYER_UNSPECIFIED:
		case IBV_LINK_LAYER_INFINIBAND:
			return "IB";
		case IBV_LINK_LAYER_ETHERNET:
			return "Ethernet";
		default:
			return "Unknown";
	}
}

/******************************************************************************
 * Try to parse a string to a verbs link layer or LINK_FAILURE
 ******************************************************************************/
const int str_link_layer(const char *str)
{
	if (strncasecmp("IB", str, 2) == 0)
		return IBV_LINK_LAYER_INFINIBAND;
	else if (strncasecmp("Ethernet", str, 8) == 0)
		return IBV_LINK_LAYER_ETHERNET;
	else
		return LINK_FAILURE;
}

/******************************************************************************
 *
 ******************************************************************************/
enum ctx_device ib_dev_name(struct ibv_context *context)
{
	enum ctx_device dev_fname = UNKNOWN;
	struct ibv_device_attr attr;

	if (ibv_query_device(context,&attr)) {
		dev_fname = DEVICE_ERROR;
	}

	else if (attr.vendor_id == 5157) {

		switch (attr.vendor_part_id >> 12) {
			case 10 :
			case 4  : dev_fname = CHELSIO_T4; break;
			case 11 :
			case 5  : dev_fname = CHELSIO_T5; break;
			case 6  : dev_fname = CHELSIO_T6; break;
			default : dev_fname = UNKNOWN; break;
		}

		/* Assuming it's Mellanox HCA or unknown.
		If you want Inline support in other vendor devices, please send patch to gilr@dev.mellanox.co.il
		*/
	} else if (attr.vendor_id == 0x8086) {
		switch (attr.vendor_part_id) {
			case 14289 : dev_fname = INTEL_GEN1; break;
			case 5522  : dev_fname = INTEL_GEN2; break;
			default    : dev_fname = INTEL_GEN2; break;
		}
	} else if (attr.vendor_id == 0x209b) {
		switch (attr.vendor_part_id) {
			case 0x1000: dev_fname = TCU1; break;
			case 0x1001: dev_fname = TCU1_VF; break;
			case 0x1008: dev_fname = TCUX1; break;
			case 0x1009: dev_fname = TCUX1_VF; break;
			default    : dev_fname = UNKNOWN; break;
		}
	} else if (attr.vendor_id == 0x1f67) {
		switch (attr.vendor_part_id) {
			case 0x1021 : dev_fname = YUNSILICON_DIAMOND; break;
			case 0x1023 : dev_fname = YUNSILICON_DIAMOND_NEXT; break;
			default     : dev_fname = YUNSILICON_ANDES; break;
		}
	} else if (attr.vendor_id == 0x1f0f) {
		switch (attr.vendor_part_id) {
			case 0x3403 : dev_fname = NBL_LEONIS; break; /* leonis snic v3r1 pf */
			case 0x3404 : dev_fname = NBL_LEONIS; break;
			case 0x3405 : dev_fname = NBL_LEONIS; break;
			case 0x3406 : dev_fname = NBL_LEONIS; break;
			case 0x3407 : dev_fname = NBL_LEONIS; break;
			case 0x3408 : dev_fname = NBL_LEONIS; break;
			case 0x3409 : dev_fname = NBL_LEONIS; break;
			case 0x340A : dev_fname = NBL_LEONIS; break;
			case 0x340B : dev_fname = NBL_LEONIS; break;
			case 0x340C : dev_fname = NBL_LEONIS; break;
			case 0x340D : dev_fname = NBL_LEONIS; break;
			case 0x340E : dev_fname = NBL_LEONIS; break;
			case 0x340F : dev_fname = NBL_LEONIS; break;
			case 0x3410 : dev_fname = NBL_LEONIS; break;
			case 0x3411 : dev_fname = NBL_LEONIS; break;
			case 0x3412 : dev_fname = NBL_LEONIS; break;
			case 0x3413 : dev_fname = NBL_LEONIS; break; /* leonis snic v3r1 vf nbl_dev */
			case 0x1047 : dev_fname = NBL_DF200; break; /* DF200 */
			case 0x1226 : dev_fname = NBL_DF200; break; /* DF200 */
			case 0x1227 : dev_fname = NBL_DF200; break; /* DF200 */
			case 0x3500 : dev_fname = NBL_DRACO; break; /* DRACO pf */
			case 0x3501 : dev_fname = NBL_DRACO; break;
			case 0x3502 : dev_fname = NBL_DRACO; break;
			case 0x3503 : dev_fname = NBL_DRACO; break;
			case 0x3504 : dev_fname = NBL_DRACO; break;
			case 0x3505 : dev_fname = NBL_DRACO; break;
			case 0x3506 : dev_fname = NBL_DRACO; break;
			case 0x3507 : dev_fname = NBL_DRACO; break;
			case 0x3508 : dev_fname = NBL_DRACO; break;
			case 0x3509 : dev_fname = NBL_DRACO; break;
			case 0x350A : dev_fname = NBL_DRACO; break; /* DRACO vf nbl_dev */
			case 0x1610 : dev_fname = NBL_RNIC400; break; /* RNIC400 */
			default     : dev_fname = NBL_LEONIS;
		}
	} else if (attr.vendor_id == 0x1dd8) {
		dev_fname = PENSANDO_ALL;
	} else if (attr.vendor_id == 0x2122) {
		switch (attr.vendor_part_id) {
		case 0x1002:
			dev_fname = RESNICS_C3000;
			break;
		default:
			dev_fname = UNKNOWN;
			break;
		}
	} else {

		//coverity[uninit_use]
		switch (attr.vendor_part_id) {
			case 4099  : dev_fname = CONNECTX3; break;
			case 4100  : dev_fname = CONNECTX3; break;
			case 4103  : dev_fname = CONNECTX3_PRO; break;
			case 4104  : dev_fname = CONNECTX3_PRO; break;
			case 4113  : dev_fname = CONNECTIB; break;
			case 4115  : dev_fname = CONNECTX4; break;
			case 4116  : dev_fname = CONNECTX4; break;
			case 4117  : dev_fname = CONNECTX4LX; break;
			case 4118  : dev_fname = CONNECTX4LX; break;
			case 4119  : dev_fname = CONNECTX5; break;
			case 4120  : dev_fname = CONNECTX5; break;
			case 4121  : dev_fname = CONNECTX5EX; break;
			case 4122  : dev_fname = CONNECTX5EX; break;
			case 4123  : dev_fname = CONNECTX6; break;
			case 4124  : dev_fname = CONNECTX6; break;
			case 4125  : dev_fname = CONNECTX6DX; break;
			case 4126  : dev_fname = MLX5GENVF; break;
			case 4127  : dev_fname = CONNECTX6LX; break;
			case 4129  : dev_fname = CONNECTX7; break;
			case 4131  : dev_fname = CONNECTX8; break;
			case 4133  : dev_fname = CONNECTX9; break;
			case 4135  : dev_fname = CONNECTX10; break;
			case 41682 : dev_fname = BLUEFIELD; break;
			case 41683 : dev_fname = BLUEFIELD; break;
			case 41686 : dev_fname = BLUEFIELD2; break;
			case 41692 : dev_fname = BLUEFIELD3; break;
			case 41695 : dev_fname = BLUEFIELD4; break;
			case 26418 : dev_fname = CONNECTX2; break;
			case 26428 : dev_fname = CONNECTX2; break;
			case 26438 : dev_fname = CONNECTX2; break;
			case 26448 : dev_fname = CONNECTX2; break;
			case 26458 : dev_fname = CONNECTX2; break;
			case 26468 : dev_fname = CONNECTX2; break;
			case 26478 : dev_fname = CONNECTX2; break;
			case 25408 : dev_fname = CONNECTX;  break;
			case 25418 : dev_fname = CONNECTX;  break;
			case 25428 : dev_fname = CONNECTX;  break;
			case 25448 : dev_fname = CONNECTX;  break;
			case 1824  : dev_fname = SKYHAWK;   break;
			case 5684  : dev_fname = QLOGIC_E4; break;
			case 5700  : dev_fname = QLOGIC_E4; break;
			case 5716  : dev_fname = QLOGIC_E4; break;
			case 5718  : dev_fname = QLOGIC_E4; break;
			case 5734  : dev_fname = QLOGIC_E4; break;
			case 32880 : dev_fname = QLOGIC_AH; break;
			case 32881 : dev_fname = QLOGIC_AH; break;
			case 32882 : dev_fname = QLOGIC_AH; break;
			case 32883 : dev_fname = QLOGIC_AH; break;
			case 32912 : dev_fname = QLOGIC_AH; break;
			case 33136 : dev_fname = QLOGIC_AHP; break;
			case 33168 : dev_fname = QLOGIC_AHP; break;
			case 5638  : dev_fname = NETXTREME; break;
			case 5652  : dev_fname = NETXTREME; break;
			case 5824  : dev_fname = NETXTREME; break;
			case 5825  : dev_fname = NETXTREME; break;
			case 5827  : dev_fname = NETXTREME; break;
			case 5839  : dev_fname = NETXTREME; break;
			case 5846  : dev_fname = NETXTREME; break;
			case 5847  : dev_fname = NETXTREME; break;
			case 5848  : dev_fname = NETXTREME; break;
			case 5849  : dev_fname = NETXTREME; break;
			case 5855  : dev_fname = NETXTREME; break;
			case 5858  : dev_fname = NETXTREME; break;
			case 5859  : dev_fname = NETXTREME; break;
			case 5861  : dev_fname = NETXTREME; break;
			case 5867  : dev_fname = NETXTREME; break;
			case 5869  : dev_fname = NETXTREME; break;
			case 5871  : dev_fname = NETXTREME; break;
			case 5872  : dev_fname = NETXTREME; break;
			case 5873  : dev_fname = NETXTREME; break;
			case 5968  : dev_fname = NETXTREME; break;
			case 5984  : dev_fname = NETXTREME; break;
			case 6008  : dev_fname = NETXTREME; break;
			case 6014  : dev_fname = NETXTREME; break;
			case 6016  : dev_fname = NETXTREME; break;
			case 6169  : dev_fname = NETXTREME; break;
			case 6185  : dev_fname = NETXTREME; break;
			case 55296 : dev_fname = NETXTREME; break;
			case 55298 : dev_fname = NETXTREME; break;
			case 55300 : dev_fname = NETXTREME; break;
			case 61344 : dev_fname = EFA; break; /* efa0 */
			case 61345 : dev_fname = EFA; break; /* efa1 */
			case 61346 : dev_fname = EFA; break; /* efa2 */
			case 61347 : dev_fname = EFA; break; /* efa3 */
			case 61348 : dev_fname = EFA; break; /* efa4 */
			case 4223  : dev_fname = ERDMA; break;
			case 41506 : dev_fname = HNS; break;
			case 41507 : dev_fname = HNS; break;
			case 41508 : dev_fname = HNS; break;
			case 41509 : dev_fname = HNS; break;
			case 41510 : dev_fname = HNS; break;
			case 41512 : dev_fname = HNS; break;
			case 41519 : dev_fname = HNS; break;
			case 8272 : dev_fname = THEAD_NIC; break;
			case 8273 : dev_fname = THEAD_NIC; break;
			default	   : dev_fname = UNKNOWN;
		}
	}

	return dev_fname;
}

/******************************************************************************
 *
 ******************************************************************************/
enum ibv_mtu set_mtu(struct ibv_context *context,uint8_t ib_port,int user_mtu)
{
	struct ibv_port_attr port_attr;
	enum ibv_mtu curr_mtu;

	if (ibv_query_port(context,ib_port,&port_attr)) {
		fprintf(stderr," Error when trying to query port\n");
		exit(1);
	}

	/* User did not ask for specific mtu. */
	if (user_mtu == 0) {
		enum ctx_device current_dev = ib_dev_name(context);
		curr_mtu = port_attr.active_mtu;
		/* CX3_PRO and CX3 have a HW bug in 4K MTU, so we're forcing it to be 2K MTU */
		if (curr_mtu == IBV_MTU_4096 && (current_dev == CONNECTX3_PRO || current_dev == CONNECTX3))
			curr_mtu = IBV_MTU_2048;
	}

	else {
		switch (user_mtu) {
			case 256  :	curr_mtu = IBV_MTU_256;	 break;
			case 512  : curr_mtu = IBV_MTU_512;	 break;
			case 1024 :	curr_mtu = IBV_MTU_1024; break;
			case 2048 :	curr_mtu = IBV_MTU_2048; break;
			case 4096 :	curr_mtu = IBV_MTU_4096; break;
			default   :
					fprintf(stderr," Invalid MTU - %d \n",user_mtu);
					fprintf(stderr," Please choose mtu from {256,512,1024,2048,4096}\n");
					//coverity[uninit_use_in_call]
					fprintf(stderr," Will run with the port active mtu - %d\n",port_attr.active_mtu);
					curr_mtu = port_attr.active_mtu;
		}

		if (curr_mtu > port_attr.active_mtu) {
			fprintf(stdout,"Requested mtu is higher than active mtu \n");
			fprintf(stdout,"Changing to active mtu - %d\n",port_attr.active_mtu);
			curr_mtu = port_attr.active_mtu;
		}
	}
	return curr_mtu;
}

/******************************************************************************
 * Set both link layers and return SUCCESS if both ports are active.
 * FAILURE is returned when requested port/link is not active/known except
 * when the link type is over-rode (--force-link="..."), in which case FAILURE
 * is returned only when the link(s) are not active.
 *
 * When --force-link is specified both ports are over-rode (ie no support for
 * forcing different link types on different ports).
 ******************************************************************************/
static int set_link_layer(struct ibv_context *context, struct perftest_parameters *params)
{
	struct ibv_port_attr port_attr;
	int8_t curr_link = params->link_type;

	if (ibv_query_port(context, params->ib_port, &port_attr)) {
		fprintf(stderr, " Unable to query port %d attributes\n", params->ib_port);
		return FAILURE;
	}

	if (curr_link == LINK_UNSPEC) {
		//coverity[uninit_use]
		params->link_type = port_attr.link_layer;
	}

	if (port_attr.state != IBV_PORT_ACTIVE) {
		fprintf(stderr, " Port number %d state is %s\n"
				,params->ib_port
				,portStates[port_attr.state]);
		return FAILURE;
	}

	if (strcmp("Unknown", link_layer_str(params->link_type)) == 0) {
		fprintf(stderr, "Link layer on port %d is Unknown\n", params->ib_port);
		return FAILURE;
	}

	if (params->dualport == ON) {
		curr_link = params->link_type2;
		if (ibv_query_port(context, params->ib_port2, &port_attr)) {
			fprintf(stderr, " Unable to query port %d attributes\n", params->ib_port2);
			return FAILURE;
		}

		if (curr_link == LINK_UNSPEC)
			params->link_type2 = port_attr.link_layer;

		if (port_attr.state != IBV_PORT_ACTIVE) {
			fprintf(stderr, " Port number %d state is %s\n"
				,params->ib_port2
				,portStates[port_attr.state]);
			return FAILURE;
		}

		if (strcmp("Unknown", link_layer_str(params->link_type2)) == 0) {
			fprintf(stderr, "Link layer on port %d is Unknown\n", params->ib_port2);
			return FAILURE;
		}
	}

	return SUCCESS;
}

static int get_device_max_reads_dc(struct ibv_context *context)
{
#ifdef HAVE_MLX5_DEVX
	uint32_t in[DEVX_ST_SZ_DW(query_hca_cap_in)] = {};
	uint32_t out[DEVX_ST_SZ_DW(query_hca_cap_out)] = {};
	uint16_t opmod = HCA_CAP_OPMOD_GET_CUR;
	int ret;

	DEVX_SET(query_hca_cap_in, in, opcode, MLX5_CMD_OP_QUERY_HCA_CAP);
	DEVX_SET(query_hca_cap_in, in, op_mod, opmod);

	ret = mlx5dv_devx_general_cmd(context, in, sizeof(in), out,
				      sizeof(out));
	if (!ret)
		return (1 << DEVX_GET(query_hca_cap_out, out,
				      cmd_hca_cap.log_max_ra_req_dc));
#endif
	return 0;
}

static int get_device_max_reads(struct ibv_context *context,
				struct perftest_parameters *user_param)
{
	struct ibv_device_attr attr;
	int max_reads = 0;

	if (user_param->connection_type == DC)
		max_reads = get_device_max_reads_dc(context);
	if (!max_reads && !ibv_query_device(context,&attr)) {
		//coverity[uninit_use]
		max_reads = attr.max_qp_rd_atom;
	}
	return max_reads;
}

/******************************************************************************
 *
 ******************************************************************************/
static int ctx_set_out_reads(struct ibv_context *context,
			     struct perftest_parameters *user_param)
{
	int max_reads = 0;
	int num_user_reads = user_param->out_reads;

	max_reads = get_device_max_reads(context, user_param);

	if (num_user_reads > max_reads) {
		printf(RESULT_LINE);
		fprintf(stderr," Number of outstanding reads is above max = %d\n",max_reads);
		fprintf(stderr," Changing to that max value\n");
		num_user_reads = max_reads;
	}
	else if (num_user_reads <= 0) {
		num_user_reads = max_reads;
	}

	return num_user_reads;
}

/******************************************************************************
 *
 ******************************************************************************/
static void ctx_set_max_inline(struct ibv_context *context,struct perftest_parameters *user_param)
{
	enum ctx_device current_dev = ib_dev_name(context);

	if (current_dev == UNKNOWN || current_dev == DEVICE_ERROR) {

		if (user_param->inline_size != DEF_INLINE) {
			printf(RESULT_LINE);
			fprintf(stderr,"Device not recognized to implement inline feature. Disabling it\n");
		}
		user_param->inline_size = 0;
		return;
	}

	if (user_param->inline_size == DEF_INLINE) {
		if (user_param->memory_type == MEMORY_CUDA || user_param->memory_type == MEMORY_MUSA || user_param->memory_type == MEMORY_SUPA || user_param->memory_type == MEMORY_ZE){
			user_param->inline_size = 0;
			printf("Perftest doesn't supports device memory tests with inline messages: inline size set to 0\n");
			return;
		}

		if (user_param->memory_type == MEMORY_MLU){
			user_param->inline_size = 0;
			printf("Perftest doesn't supports MLU tests with inline messages: inline size set to 0\n");
			return;
		}

		if (user_param->memory_type == MEMORY_DM){
			user_param->inline_size = 0;
			return;
		}

		if (user_param->use_mr_iova) {
			user_param->inline_size = 0;
			printf("Perftest doesn't support --mr_iova with inline messages: inline size set to 0\n");
			return;
		}

		if (user_param->tst == LAT) {
			switch(user_param->verb) {
				case WRITE_IMM:
				case WRITE: user_param->inline_size = (user_param->connection_type == DC)? DEF_INLINE_DC : DEF_INLINE_WRITE; break;
				case SEND_IMM:
				case SEND : user_param->inline_size = (user_param->connection_type == DC)? DEF_INLINE_DC : (user_param->connection_type == UD)? DEF_INLINE_SEND_UD :
					    DEF_INLINE_SEND_RC_UC_XRC ; break;
				default   : user_param->inline_size = 0;
			}
			if (current_dev == NETXTREME || current_dev == ERDMA ||
			    current_dev == RESNICS_C3000)
				user_param->inline_size = 96;
			else if (current_dev == EFA || current_dev == HNS ||
				 current_dev == YUNSILICON_ANDES)
				user_param->inline_size = 32;
			else if (current_dev == QLOGIC_E4)
				user_param->inline_size = 128;
			else if (current_dev == INTEL_GEN1)
				user_param->inline_size = 48;
			else if (current_dev == INTEL_GEN2)
				user_param->inline_size = 101;
			else if (current_dev == YUNSILICON_DIAMOND ||
				 current_dev == YUNSILICON_DIAMOND_NEXT)
				user_param->inline_size = 64;
			else if (current_dev == NBL_LEONIS) {
				if (user_param->connection_type == UD)
					user_param->inline_size = 0;
				else
					user_param->inline_size = 32;
			} else if (current_dev == NBL_DF200 || current_dev == NBL_DRACO || current_dev == NBL_RNIC400) {
                                if (user_param->connection_type == UD)
                                        user_param->inline_size = 434;
                                else
                                        user_param->inline_size = 465;
			} else if (current_dev == THEAD_NIC)
				user_param->inline_size = 256;

		} else {
			user_param->inline_size = 0;
		}
	}

	return;
}
/******************************************************************************
 *
 ******************************************************************************/
void set_raw_eth_parameters(struct perftest_parameters *user_param)
{

	if (user_param->is_new_raw_eth_param == 1 && user_param->is_old_raw_eth_param == 1) {
		printf(RESULT_LINE);
		fprintf(stderr," Invalid Command line.\nMix of source with local|remote and dest with local|remote is not supported.\n");
		fprintf(stderr,"For L2 tests you must enter local and remote mac  by this format --local_mac XX:XX:XX:XX:XX:XX --remote_mac XX:XX:XX:XX:XX:XX\n");
		fprintf(stderr,"For L3 tests You must add also local and remote ip  by this format --local_ip X.X.X.X --remote_ip X.X.X.X\n");
		fprintf(stderr,"For L4 you need to add also local and remote port  by this format --local_port XXXX  --remote_port XXXX\n");
		exit(1);
	}
	if (user_param->is_new_raw_eth_param) {
		memcpy(user_param->source_mac, user_param->local_mac, MAC_ARR_LEN);
		memcpy(user_param->dest_mac, user_param->remote_mac, MAC_ARR_LEN);

		if (user_param->machine == SERVER) {
			user_param->server_ip = user_param->local_ip;
			user_param->client_ip = user_param->remote_ip;
			user_param->server_port = user_param->local_port;
			user_param->client_port = user_param->remote_port;
		} else if (user_param->machine == CLIENT) {
			user_param->server_ip = user_param->remote_ip;
			user_param->client_ip = user_param->local_ip;
			user_param->server_port = user_param->remote_port;
			user_param->client_port = user_param->local_port;
		}
	}
}
/******************************************************************************
 *
 ******************************************************************************/
int parser(struct perftest_parameters *user_param,char *argv[], int argc)
{
	int c,size_len;
	int qp_histogram_aux_given = 0;
	int size_factor = 1;
	static int run_inf_flag = 0;
	static int report_fmt_flag = 0;
	static int srq_flag = 0;
	static int use_null_mr_flag = 0;
	static int report_both_flag = 0;
	static int is_reversed_flag = 0;
	static int pkey_flag = 0;
	static int tcp_flag = 0;
	static int burst_size_flag = 0;
	static int typical_pkt_size_flag = 0;
	static int rate_limit_flag = 0;
	static int rate_units_flag = 0;
	static int rate_limit_type_flag = 0;
	static int verbosity_output_flag = 0;
	static int cpu_util_flag = 0;
	static int out_json_flag = 0;
	static int out_json_file_flag = 0;
	static int qp_histogram_flag = 0;
	static int qp_histogram_interval_flag = 0;
	static int qp_histogram_core_flag = 0;
	static int qp_histogram_full_flag = 0;
	static int qp_histogram_file_flag = 0;
	static int latency_gap_flag = 0;
	static int flow_label_flag = 0;
	static int retry_count_flag = 0;
	static int dont_xchg_versions_flag = 0;
	static int use_cuda_flag = 0;
	static int use_cuda_bus_id_flag = 0;
	static int use_cuda_dmabuf_flag = 0;
	static int use_cuda_pcie_mapping_flag = 0;
	static int use_data_direct_flag = 0;
	static int cuda_mem_type_flag = 0;
	static int use_supa_flag = 0;
	static int use_supa_bus_id_flag = 0;
	static int use_supa_dmabuf_flag = 0;
	static int use_musa_flag = 0;
	static int use_musa_bus_id_flag = 0;
	static int use_musa_dmabuf_flag = 0;
	static int use_musa_pcie_mapping_flag = 0;
	static int use_rocm_flag = 0;
	static int use_rocm_bus_id_flag = 0;
	static int use_rocm_dmabuf_flag = 0;
	static int use_ze_flag = 0;
	static int use_neuron_flag = 0;
	static int use_neuron_dmabuf_flag = 0;
	static int use_hl_flag = 0;
	static int use_mlu_flag = 0;
	static int use_mlu_dmabuf_flag = 0;
	static int use_opencl_flag = 0;
	static int opencl_platform_id_flag = 0;
	static int use_ib_dm_dmabuf_flag = 0;
	static int use_cc_unprotected_flag = 0;
	static int use_system_dmabuf_flag = 0;
	static int gpu_touch_flag = 0;
	static int disable_pcir_flag = 0;
	static int mmap_file_flag = 0;
	static int mmap_offset_flag = 0;
	static int mr_iova_flag = 0;
	static int ipv6_flag = 0;
	static int ipv6_addr_flag = 0;
	static int raw_ipv6_flag = 0;
	static int report_per_port_flag = 0;
	static int odp_flag = 0;
	static int hugepages_flag = 0;
	static int old_post_send_flag = 0;
	static int use_promiscuous_flag = 0;
	static int use_sniffer_flag = 0;
	static int raw_mcast_flag = 0;
	static int mr_per_qp_flag = 0;
	static int dlid_flag = 0;
	static int tclass_flag = 0;
	static int wait_destroy_flag = 0;
	static int flows_flag = 0;
	static int flows_burst_flag = 0;
	static int force_link_flag = 0;
	static int source_ip_flag = 0;
	static int local_ip_flag = 0;
	static int remote_ip_flag = 0;
	static int local_port_flag = 0;
	static int remote_port_flag = 0;
	static int local_mac_flag = 0;
	static int remote_mac_flag = 0;
	static int reply_every_flag = 0;
	static int perform_warm_up_flag = 0;
	static int use_ooo_flag = 0;
	static int vlan_en = 0;
	static int vlan_pcp_flag = 0;
	static int recv_post_list_flag = 0;
	static int payload_flag = 0;
	static int use_write_with_imm_flag = 0;
	static int use_send_with_imm_flag = 0;
	static int validation_fill_flag = 0;
	static int data_start_value_flag = 0;
	static int dump_full_buffers_flag = 0;
	#ifdef HAVE_SRD_WITH_UNSOLICITED_WRITE_RECV
	static int unsolicited_write_flag = 0;
	#endif
	#ifdef HAVE_DCS
	static int log_dci_streams_flag = 0;
	static int log_active_dci_streams_flag = 0;
	static int log_active_dci_streams_flag_was_ever_set = 0;
	#endif
	#ifdef HAVE_AES_XTS
	static int aes_xts_flag = 0;
	static int encrypt_on_tx_flag = 0;
	static int sig_before_flag = 0;
	static int aes_block_size_flag = 0;
	static int data_enc_keys_number_flag = 0;
	static int kek_path_flag = 0;
	static int credentials_path_flag = 0;
	static int data_enc_key_app_path_flag = 0;
	#endif
	#ifdef HAVE_HNSDV
	static int congest_type_flag = 0;
	#endif
	#ifdef HAVE_TD_API
	static int no_lock_flag = 0;
	#endif
	#ifdef HAVE_OOO_RECV_WRS
	static int no_enhanced_reorder_flag = 0;
	#endif
	static int connectionless_flag = 0;
	static int cqe_poll_flag = 0;
	static int disable_dynamic_polling_flag = 0;
	#ifdef HAVE_REG_MR_EX
	static int tph_mem_flag = 0;
	static int cpu_id_flag = 0;
	static int processing_hints_flag = 0;
	#endif

	static int pin_cores_flag = 0;
	static int numa_node_flag = 0;
	static int disable_numa_flag = 0;

	#ifdef HAVE_SIG_OFFLOAD
	static int sig_offload_flag = 0;
	#endif

	static int data_validation_flag = 0;
	static int data_validation_debug_flag = 0;

	char *server_ip = NULL;
	char *client_ip = NULL;
	char *local_ip = NULL;
	char *remote_ip = NULL;
	char *not_int_ptr = NULL;

	int *duplicates_checker = NULL;

	init_perftest_params(user_param);

	if(user_param->connection_type == RawEth)
		user_param->machine = UNCHOSEN;

	while (1) {
		int long_option_index = -1;
		static const struct option long_options[] = {
			{ .name = "port",		.has_arg = 1, .val = 'p' },
			{ .name = "ib-dev",		.has_arg = 1, .val = 'd' },
			{ .name = "ib-port",		.has_arg = 1, .val = 'i' },
			{ .name = "mtu",		.has_arg = 1, .val = 'm' },
			{ .name = "size",		.has_arg = 1, .val = 's' },
			{ .name = "iters",		.has_arg = 1, .val = 'n' },
			{ .name = "tx-depth",		.has_arg = 1, .val = 't' },
			{ .name = "qp-timeout",		.has_arg = 1, .val = 'u' },
			{ .name = "sl",			.has_arg = 1, .val = 'S' },
			{ .name = "gid-index",		.has_arg = 1, .val = 'x' },
			{ .name = "all",		.has_arg = 0, .val = 'a' },
			{ .name = "CPU-freq",		.has_arg = 0, .val = 'F' },
			{ .name = "connection",		.has_arg = 1, .val = 'c' },
			{ .name = "qp",			.has_arg = 1, .val = 'q' },
			{ .name = "events",		.has_arg = 0, .val = 'e' },
			{ .name = "vector",		.has_arg = 1, .val = 'X' },
			{ .name = "inline_size",	.has_arg = 1, .val = 'I' },
			{ .name = "outs",		.has_arg = 1, .val = 'o' },
			{ .name = "mcg",		.has_arg = 0, .val = 'g' },
			{ .name = "comm_rdma_cm",	.has_arg = 0, .val = 'z' },
			{ .name = "rdma_cm",		.has_arg = 0, .val = 'R' },
			{ .name = "tos",		.has_arg = 1, .val = 'T' },
			{ .name = "hop_limit",		.has_arg = 1, .val = 'L' },
			{ .name = "help",		.has_arg = 0, .val = 'h' },
			{ .name = "MGID",		.has_arg = 1, .val = 'M' },
			{ .name = "rx-depth",		.has_arg = 1, .val = 'r' },
			{ .name = "bidirectional",	.has_arg = 0, .val = 'b' },
			{ .name = "cq-mod",		.has_arg = 1, .val = 'Q' },
			{ .name = "noPeak",		.has_arg = 0, .val = 'N' },
			{ .name = "version",		.has_arg = 0, .val = 'V' },
			{ .name = "report-cycles",	.has_arg = 0, .val = 'C' },
			{ .name = "report-histogrm",	.has_arg = 0, .val = 'H' },
			{ .name = "report-unsorted",	.has_arg = 0, .val = 'U' },
			{ .name = "atomic_type",	.has_arg = 1, .val = 'A' },
			{ .name = "dualport",		.has_arg = 0, .val = 'O' },
			{ .name = "post_list",		.has_arg = 1, .val = 'l' },
			{ .name = "duration",		.has_arg = 1, .val = 'D' },
			{ .name = "margin",		.has_arg = 1, .val = 'f' },
			{ .name = "source_mac",		.has_arg = 1, .val = 'B' },
			{ .name = "dest_mac",		.has_arg = 1, .val = 'E' },
			{ .name = "dest_ip",		.has_arg = 1, .val = 'J' },
			{ .name = "source_ip",		.has_arg = 1, .val = 'j' },
			{ .name = "dest_port",		.has_arg = 1, .val = 'K' },
			{ .name = "source_port",	.has_arg = 1, .val = 'k' },
			{ .name = "ethertype",		.has_arg = 1, .val = 'Y' },
			{ .name = "limit_bw",		.has_arg = 1, .val = 'w' },
			{ .name = "limit_msgrate",	.has_arg = 1, .val = 'y' },
			{ .name = "server",		.has_arg = 0, .val = 'Z' },
			{ .name = "client",		.has_arg = 0, .val = 'P' },
			{ .name = "mac_fwd",		.has_arg = 0, .val = 'v' },
			{ .name = "use_rss",		.has_arg = 0, .val = 'G' },
			{ .name = "report-counters",	.has_arg = 1, .val = 'W' },
			{ .name = "force-link",		.has_arg = 1, .flag = &force_link_flag, .val = 1},
			{ .name = "remote_mac",		.has_arg = 1, .flag = &remote_mac_flag, .val = 1 },
			{ .name = "local_mac",		.has_arg = 1, .flag = &local_mac_flag, .val = 1 },
			{ .name = "remote_ip",		.has_arg = 1, .flag = &remote_ip_flag, .val = 1 },
			{ .name = "local_ip",		.has_arg = 1, .flag = &local_ip_flag, .val = 1 },
			{ .name = "remote_port",	.has_arg = 1, .flag = &remote_port_flag, .val = 1 },
			{ .name = "local_port",		.has_arg = 1, .flag = &local_port_flag, .val = 1 },
			{ .name = "run_infinitely",	.has_arg = 0, .flag = &run_inf_flag, .val = 1 },
			{ .name = "report_gbits",	.has_arg = 0, .flag = &report_fmt_flag, .val = 1},
			{ .name = "use-srq",		.has_arg = 0, .flag = &srq_flag, .val = 1},
			#ifdef HAVE_TD_API
			{ .name = "no_lock",		.has_arg = 0, .flag = &no_lock_flag, .val = 1},
			#endif
			{ .name = "use-null-mr",	.has_arg = 0, .flag = &use_null_mr_flag, .val = 1},
			{ .name = "report-both",	.has_arg = 0, .flag = &report_both_flag, .val = 1},
			{ .name = "reversed",		.has_arg = 0, .flag = &is_reversed_flag, .val = 1},
			{ .name = "pkey_index",		.has_arg = 1, .flag = &pkey_flag, .val = 1},
			{ .name = "tcp",		.has_arg = 0, .flag = &tcp_flag, .val = 1},
			{ .name = "burst_size",		.has_arg = 1, .flag = &burst_size_flag, .val = 1},
			{ .name = "typical_pkt_size",	.has_arg = 1, .flag = &typical_pkt_size_flag, .val = 1},
			{ .name = "rate_limit",		.has_arg = 1, .flag = &rate_limit_flag, .val = 1},
			{ .name = "rate_limit_type",	.has_arg = 1, .flag = &rate_limit_type_flag, .val = 1},
			{ .name = "rate_units",		.has_arg = 1, .flag = &rate_units_flag, .val = 1},
			{ .name = "output",		.has_arg = 1, .flag = &verbosity_output_flag, .val = 1},
			{ .name = "cpu_util",		.has_arg = 0, .flag = &cpu_util_flag, .val = 1},
			{ .name = "out_json",		.has_arg = 0, .flag = &out_json_flag, .val = 1},
			{ .name = "out_json_file",	.has_arg = 1, .flag = &out_json_file_flag, .val = 1},
			{ .name = "qp-histogram",	.has_arg = 0, .flag =
				&qp_histogram_flag, .val = 1},
			{ .name = "qp-histogram-interval-ms", .has_arg = 1,
				.flag = &qp_histogram_interval_flag, .val = 1},
			{ .name = "qp-histogram-core", .has_arg = 1, .flag =
				&qp_histogram_core_flag, .val = 1},
			{ .name = "qp-histogram-full", .has_arg = 0, .flag =
				&qp_histogram_full_flag, .val = 1},
			{ .name = "qp-histogram-file", .has_arg = 1, .flag =
				&qp_histogram_file_flag, .val = 1},
			{ .name = "latency_gap",	.has_arg = 1, .flag = &latency_gap_flag, .val = 1},
			{ .name = "flow_label",		.has_arg = 1, .flag = &flow_label_flag, .val = 1},
			{ .name = "retry_count",	.has_arg = 1, .flag = &retry_count_flag, .val = 1},
			{ .name = "dont_xchg_versions",	.has_arg = 0, .flag = &dont_xchg_versions_flag, .val = 1},
			{ .name = "payload_file_path",	.has_arg = 1, .flag = &payload_flag, .val = 1},
			{ .name = "use_cuda",		.has_arg = 1, .flag = &use_cuda_flag, .val = 1},
			{ .name = "use_cuda_bus_id",	.has_arg = 1, .flag = &use_cuda_bus_id_flag, .val = 1},
			{ .name = "use_cuda_dmabuf",	.has_arg = 0, .flag = &use_cuda_dmabuf_flag, .val = 1},
			{ .name = "use_cuda_pcie_mapping", .has_arg = 0, .flag = &use_cuda_pcie_mapping_flag, .val = 1},
			{ .name = "use_data_direct",	.has_arg = 0, .flag = &use_data_direct_flag, .val = 1},
			{ .name = "cuda_mem_type",	.has_arg = 1, .flag = &cuda_mem_type_flag, .val = 1},
			{ .name = "use_supa",		.has_arg = 1, .flag = &use_supa_flag, .val = 1},
			{ .name = "use_supa_bus_id",	.has_arg = 1, .flag = &use_supa_bus_id_flag, .val = 1},
			{ .name = "use_supa_dmabuf",	.has_arg = 0, .flag = &use_supa_dmabuf_flag, .val = 1},
			{ .name = "use_musa",		.has_arg = 1, .flag = &use_musa_flag, .val = 1},
			{ .name = "use_musa_bus_id",	.has_arg = 1, .flag = &use_musa_bus_id_flag, .val = 1},
			{ .name = "use_musa_dmabuf",	.has_arg = 0, .flag = &use_musa_dmabuf_flag, .val = 1},
			{ .name = "use_musa_pcie_mapping", .has_arg = 0, .flag = &use_musa_pcie_mapping_flag, .val = 1},
			{ .name = "use_rocm",		.has_arg = 1, .flag = &use_rocm_flag, .val = 1},
			{ .name = "use_rocm_bus_id",	.has_arg = 1, .flag = &use_rocm_bus_id_flag, .val = 1},
			{ .name = "use_rocm_dmabuf",	.has_arg = 0, .flag = &use_rocm_dmabuf_flag, .val = 1},
			{ .name = "use_ze",		.has_arg = 1, .flag = &use_ze_flag, .val = 1},
			{ .name = "use_neuron",		.has_arg = 1, .flag = &use_neuron_flag, .val = 1},
			{ .name = "use_neuron_dmabuf",	.has_arg = 0, .flag = &use_neuron_dmabuf_flag, .val = 1},
			{ .name = "use_hl",		.has_arg = 1, .flag = &use_hl_flag, .val = 1},
			{ .name = "use_mlu",		.has_arg = 1, .flag = &use_mlu_flag, .val = 1},
			{ .name = "use_mlu_dmabuf",	.has_arg = 0, .flag = &use_mlu_dmabuf_flag, .val = 1},
			{ .name = "use_opencl",         .has_arg = 1, .flag = &use_opencl_flag, .val = 1},
			{ .name = "opencl_platform_id", .has_arg = 1, .flag = &opencl_platform_id_flag, .val = 1},
			{ .name = "use_ib_dm_dmabuf",	.has_arg = 1, .flag = &use_ib_dm_dmabuf_flag, .val = 1},
			{ .name = "use_cc_unprotected", .has_arg = 0, .flag = &use_cc_unprotected_flag, .val = 1},
			{ .name = "use_sys_dmabuf",	.has_arg = 0, .flag = &use_system_dmabuf_flag, .val = 1},
			{ .name = "gpu_touch",		.has_arg = 1, .flag = &gpu_touch_flag, .val = 1},
			{ .name = "mmap",		.has_arg = 1, .flag = &mmap_file_flag, .val = 1},
			{ .name = "mmap-offset",	.has_arg = 1, .flag = &mmap_offset_flag, .val = 1},
			{ .name = "mr_iova",		.has_arg = 1, .flag = &mr_iova_flag, .val = 1},
			{ .name = "ipv6",		.has_arg = 0, .flag = &ipv6_flag, .val = 1},
			{ .name = "ipv6-addr",		.has_arg = 0, .flag = &ipv6_addr_flag, .val = 1},
			#ifdef HAVE_IPV6
			{ .name = "raw_ipv6",		.has_arg = 0, .flag = &raw_ipv6_flag, .val = 1},
			#endif
			{.name = "report-per-port", .has_arg = 0, .flag = &report_per_port_flag, .val = 1},
			{.name = "odp", .has_arg = 0, .flag = &odp_flag, .val = 1},
			{.name = "use_hugepages", .has_arg = 0, .flag = &hugepages_flag, .val = 1},
			{.name = "use_old_post_send", .has_arg = 0, .flag = &old_post_send_flag, .val = 1},
			{.name = "promiscuous", .has_arg = 0, .flag = &use_promiscuous_flag, .val = 1},
			#if defined HAVE_SNIFFER
			{.name = "sniffer", .has_arg = 0, .flag = &use_sniffer_flag, .val = 1},
			#endif
			{.name = "raw_mcast", .has_arg = 0, .flag = &raw_mcast_flag, .val = 1},

			{.name = "mr_per_qp", .has_arg = 0, .flag = &mr_per_qp_flag, .val = 1},
			{.name = "dlid", .has_arg = 1, .flag = &dlid_flag, .val = 1},
			{.name = "tclass", .has_arg = 1, .flag = &tclass_flag, .val = 1},
			{.name = "wait_destroy", .has_arg = 1, .flag = &wait_destroy_flag, .val = 1},
			{.name = "flows", .has_arg = 1, .flag = &flows_flag, .val = 1},
			{.name = "flows_burst", .has_arg = 1, .flag = &flows_burst_flag, .val = 1},
			{.name = "reply_every", .has_arg = 1, .flag = &reply_every_flag, .val = 1},
			{.name = "perform_warm_up", .has_arg = 0, .flag = &perform_warm_up_flag, .val = 1},
			{.name = "vlan_en", .has_arg = 0, .flag = &vlan_en, .val = 1},
			{.name = "vlan_pcp", .has_arg = 1, .flag = &vlan_pcp_flag, .val = 1},
			{.name = "recv_post_list", .has_arg = 1, .flag = &recv_post_list_flag, .val = 1},
			#if defined HAVE_AES_XTS
			{.name = "aes_xts", .has_arg=0 , .flag = &aes_xts_flag, .val = 1},
			{.name = "encrypt_on_tx", .has_arg=0 , .flag = &encrypt_on_tx_flag, .val = 1},
			{.name = "sig_before", .has_arg=0 , .flag = &sig_before_flag, .val = 1},
			{.name = "aes_block_size", .has_arg=1 , .flag = &aes_block_size_flag, .val = 1},
			{.name = "kek_path", .has_arg=1 , .flag = &kek_path_flag, .val = 1},
			{.name = "credentials_path", .has_arg=1 , .flag = &credentials_path_flag, .val = 1},
			{.name = "data_enc_keys_number", .has_arg=1 , .flag = &data_enc_keys_number_flag, .val = 1},
			{.name = "data_enc_key_app_path", .has_arg=1 , .flag = &data_enc_key_app_path_flag, .val = 1},
			#endif
			#if defined HAVE_DCS
			{.name = "log_dci_streams", .has_arg = 1, .flag = &log_dci_streams_flag, .val = 1},
			{.name = "log_active_dci_streams", .has_arg = 1, .flag = &log_active_dci_streams_flag, .val = 1},
			#endif
			#if defined HAVE_RO
			{.name = "disable_pcie_relaxed", .has_arg = 0, .flag = &disable_pcir_flag, .val = 1 },
			#endif
			#if defined HAVE_OOO_ATTR
			{.name = "use_ooo", .has_arg = 0, .flag = &use_ooo_flag, .val = 1},
			#endif
			#ifdef HAVE_HNSDV
			{ .name = "congest_type", .has_arg = 1, .flag = &congest_type_flag, .val = 1},
			#endif
			{.name = "bind_source_ip", .has_arg = 1, .flag = &source_ip_flag, .val = 1},
			{.name = "write_with_imm", .has_arg = 0, .flag = &use_write_with_imm_flag, .val = 1 },
			{.name = "send_with_imm", .has_arg = 0, .flag = &use_send_with_imm_flag, .val = 1 },
			#ifdef HAVE_OOO_RECV_WRS
			{ .name = "no_enhanced_reorder",		.has_arg = 0, .flag = &no_enhanced_reorder_flag, .val = 1},
			#endif
			#ifdef HAVE_SRD_WITH_UNSOLICITED_WRITE_RECV
			{.name = "unsolicited_write", .has_arg = 0, .flag = &unsolicited_write_flag, .val = 1 },
			#endif
			{.name = "connectionless", .has_arg = 0, .flag = &connectionless_flag, .val = 1 },
			{.name = "cqe_poll", .has_arg = 1, .flag = &cqe_poll_flag, .val = 1 },
			#ifdef HAVE_REG_MR_EX
			{ .name = "tph_mem",		.has_arg = 1, .flag = &tph_mem_flag, .val = 1},
			{ .name = "cpu_id",		.has_arg = 1, .flag = &cpu_id_flag, .val = 1},
			{ .name = "ph",		.has_arg = 1, .flag = &processing_hints_flag, .val = 1},
			#endif
			{ .name = "disable_dynamic_polling", .has_arg = 0, .flag = &disable_dynamic_polling_flag, .val = 1},
			#ifdef HAVE_SIG_OFFLOAD
			{.name = "sig_offload", .has_arg = 0, .flag = &sig_offload_flag, .val = 1 },
			#endif
			{.name = "data_validation", .has_arg = optional_argument, .flag = &data_validation_flag, .val = 1 },
			{.name = "data_validation_debug", .has_arg = 0, .flag = &data_validation_debug_flag, .val = 1 },
			{.name = "pin_cores", .has_arg = 1, .flag = &pin_cores_flag, .val = 1 },
			{.name = "numa_node", .has_arg = 1, .flag = &numa_node_flag, .val = 1 },
			{.name = "disable_numa", .has_arg = 0, .flag = &disable_numa_flag, .val = 1 },
			{.name = "data_validation_fill", .has_arg = 1, .flag = &validation_fill_flag, .val = 1 },
			{.name = "data_start_value", .has_arg = 1, .flag = &data_start_value_flag, .val = 1 },
			{.name = "dump_full_buffers", .has_arg = 0, .flag = &dump_full_buffers_flag, .val = 1 },
			{0}
		};
		if (!duplicates_checker) {
			int size_long_options = sizeof(long_options)/ sizeof(struct option);
			ALLOCATE(duplicates_checker, int, size_long_options);
			memset(duplicates_checker, 0, size_long_options * sizeof(int));
		}
		c = getopt_long(argc,argv,"w:y:p:d:i:m:s:n:t:u:S:x:c:q:I:o:M:r:Q:A:l:D:f:B:T:L:E:J:j:K:k:X:W:aFegzRvhbNVCHUOZP",long_options, &long_option_index);

		/* c == 0: the argumenet is a long option (example: --report_gbits) */
		/* c > 0: the argument is a short option (example: -s/--size) */
		if (c == 0) {
			if (duplicates_checker[long_option_index]) {
				fprintf(stderr," Duplicated argument: %s \n", long_options[long_option_index].name);
				free(duplicates_checker);
				return FAILURE;
			}
			duplicates_checker[long_option_index]++;
		} else if ((c >= 'A' && c <= 'Z') ||
			   (c >= 'a' && c <= 'z')) {
			/* first 52 elements of 'duplicates_checker' are saved for short options (A-Z, a-z) */
			int char_index = (c >= 'A' && c <= 'Z') ? c - 'A' : c - ('A' + 6);
			if (duplicates_checker[char_index]) {
				fprintf(stderr," Duplicated argument: -%c \n", c);
				free(duplicates_checker);
				return FAILURE;
			}
			duplicates_checker[char_index]++;
		}

		if (c == -1)
			break;

		switch (c) {
			case 'p': CHECK_VALUE(user_param->port,int,"Port",not_int_ptr); break;
			case 'd': GET_STRING(user_param->ib_devname,strdupa(optarg)); break;
			case 'i': CHECK_VALUE(user_param->ib_port,uint8_t,"IB Port",not_int_ptr);
				  if (user_param->ib_port < MIN_IB_PORT) {
					  fprintf(stderr, "IB Port can't be less than %d\n", MIN_IB_PORT);
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'm': CHECK_VALUE(user_param->mtu,int,"MTU",not_int_ptr); break;
			case 'n': CHECK_VALUE_IN_RANGE_UNS(user_param->iters,uint64_t,MIN_ITER,MAX_ITER,"Iteration num",not_int_ptr); break;
			case 't': CHECK_VALUE_IN_RANGE(user_param->tx_depth,int,MIN_TX,MAX_TX,"Tx depth",not_int_ptr); break;
			case 'T': CHECK_VALUE_IN_RANGE(user_param->tos,int,MIN_TOS,MAX_TOS,"TOS",not_int_ptr); break;
			case 'L': CHECK_VALUE_IN_RANGE(user_param->hop_limit,int,MIN_HOP_LIMIT,MAX_HOP_LIMIT,"Hop Limit",not_int_ptr); break;
			case 'u': CHECK_VALUE(user_param->qp_timeout,uint8_t,"QP Timeout",not_int_ptr); break;
			case 'S': CHECK_VALUE(user_param->sl,uint8_t,"Service Level",not_int_ptr);
				  if (user_param->sl > MAX_SL) {
					  fprintf(stderr," Only %d Service levels\n",MAX_SL);
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  if (user_param->connection_type == RawEth)
					  user_param->raw_qos = 1;
				  break;
			case 'x': CHECK_VALUE(user_param->gid_index,int,"Gid index",not_int_ptr);
				  user_param->use_gid_user = 1; break;
			case 'c': change_conn_type(&user_param->connection_type,user_param->verb,optarg); break;
			case 'q':CHECK_VALUE_IN_RANGE(user_param->num_of_qps,int,MIN_QP_NUM,MAX_QP_NUM,"num of Qps",not_int_ptr);
				  if (user_param->tst != BW && user_param->num_of_qps > 1) {
					fprintf(stderr," Multiple QPs only available on bw tests\n");
					free(duplicates_checker);
					return FAILURE;
				  }
				  break;
			case 'I': CHECK_VALUE_IN_RANGE(user_param->inline_size,int,0,MAX_INLINE,"Max inline",not_int_ptr);
				  user_param->inline_size_requested = 1;
				  if (user_param->verb == READ || user_param->verb ==ATOMIC) {
					  fprintf(stderr," Inline feature not available on READ/Atomic verbs\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'o': CHECK_VALUE(user_param->out_reads,int,"Outstanding Reads",not_int_ptr);
				  if (user_param->verb != READ && user_param->verb != ATOMIC) {
					  fprintf(stderr," Setting Outstanding reads only available on READ verb\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'M': GET_STRING(user_param->user_mgid,strdupa(optarg)); break;
			case 'r': CHECK_VALUE_IN_RANGE(user_param->rx_depth,int,MIN_RX,MAX_RX," Rx depth",not_int_ptr);
				  if (user_param->verb != SEND && user_param->verb != SEND_IMM &&
				      user_param->verb != WRITE && user_param->verb != WRITE_IMM && user_param->rx_depth > DEF_RX_RDMA) {
					  fprintf(stderr," On RDMA verbs rx depth can be only 1\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'Q': CHECK_VALUE_IN_RANGE(user_param->cq_mod,int,MIN_CQ_MOD,MAX_CQ_MOD,"CQ moderation",not_int_ptr);
				  user_param->req_cq_mod = 1;
				  break;
			case 'A':
				  if (user_param->verb != ATOMIC) {
					  fprintf(stderr," You are not running the atomic_lat/bw test!\n");
					  fprintf(stderr," To change the atomic action type, you must run one of the atomic tests\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }

				  if (strcmp(atomicTypesStr[0],optarg)==0)
					  user_param->atomicType = CMP_AND_SWAP;

				  else if (strcmp(atomicTypesStr[1],optarg)==0)
					  user_param->atomicType = FETCH_AND_ADD;

				  else {
					  fprintf(stderr," Invalid Atomic type! please choose from {CMP_AND_SWAP,FETCH_AND_ADD}\n");
					  free(duplicates_checker);
					  exit(1);
				  }
				  break;
			case 'l': CHECK_VALUE_POSITIVE(user_param->post_list,int,"Send Post List size",not_int_ptr); break;
			case 'D': CHECK_VALUE_POSITIVE(user_param->duration,int,"Duration period",not_int_ptr);
				  user_param->test_type = DURATION;
				  break;
			case 'f': CHECK_VALUE_NON_NEGATIVE(user_param->margin,int,"Margin",not_int_ptr); break;
			case 'O':
				  user_param->ib_port  = DEF_IB_PORT;
				  user_param->ib_port2 = DEF_IB_PORT2;
				  user_param->dualport = ON;
				  break;
			case 'a': user_param->test_method = RUN_ALL; break;
			case 'F': user_param->cpu_freq_f = ON; break;
			case 'V': printf("Version: %s\n",user_param->version); return VERSION_EXIT;
			case 'h': usage(argv[0], user_param->verb, user_param->tst, user_param->connection_type);
				  if(user_param->connection_type == RawEth) {
					  usage_raw_ethernet(user_param->tst);
				  }
				  return HELP_EXIT;
			case 'z': user_param->use_rdma_cm = ON; break;
			case 'R': user_param->work_rdma_cm = ON; break;
			case 's': size_len = (int)strlen(optarg);
				  if (optarg[size_len-1] == 'K') {
					  optarg[size_len-1] = '\0';
					  size_factor = 1024;
				  }
				  if (optarg[size_len-1] == 'M') {
					  optarg[size_len-1] = '\0';
					  size_factor = 1024*1024;
				  }
				  user_param->size = (uint64_t)strtol(optarg, NULL, 0) * size_factor;
				  user_param->req_size = 1;
				  if (user_param->size < 1 || user_param->size > (UINT_MAX / 2)) {
					  fprintf(stderr," Message Size should be between %d and %d\n",1,UINT_MAX/2);
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'e':
				  user_param->use_event = ON;
				  break;
			case 'X':
				  if (user_param->verb == WRITE || user_param->verb == WRITE_IMM) {
					  fprintf(stderr, " Events feature not available on WRITE verb\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  user_param->use_eq_num = ON;
				  CHECK_VALUE_IN_RANGE(user_param->eq_num, int, MIN_EQ_NUM, MAX_EQ_NUM, "EQN", not_int_ptr);
				  break;
			case 'b': user_param->duplex = ON;
				  if (user_param->tst == LAT) {
					  fprintf(stderr," Bidirectional is only available in BW test\n");
					  free(duplicates_checker);
					  return FAILURE;
				  } break;
			case 'N': user_param->noPeak = ON;
				  if (user_param->tst == LAT) {
					  fprintf(stderr," NoPeak only valid for BW tests\n");
					  free(duplicates_checker);
					  return FAILURE;
				  } break;
			case 'C':
				  if (user_param->tst != LAT) {
					  fprintf(stderr," Available only on Latency tests\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  user_param->r_flag->cycles = ON;
				  break;
			case 'g': user_param->use_mcg = ON;
				  if (user_param->verb != SEND) {
					  fprintf(stderr," MultiCast feature only available on SEND verb\n");
					  free(duplicates_checker);
					  return FAILURE;
				  } break;
			case 'H':
				  if (user_param->tst == BW) {
					  fprintf(stderr," Available only on Latency tests\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  user_param->r_flag->histogram = ON;
				  break;
			case 'U':
				  if (user_param->tst == BW) {
					fprintf(stderr," is Available only on Latency tests\n");
					free(duplicates_checker);
					  return FAILURE;
				  }
				  user_param->r_flag->unsorted = ON;
				  break;
			case 'B':
				  user_param->is_old_raw_eth_param = 1;
				  user_param->is_source_mac = ON;
				  if(parse_mac_from_str(optarg, user_param->source_mac)) {
					free(duplicates_checker);
					return FAILURE;
				  } break;
			case 'E':
				  user_param->is_old_raw_eth_param = 1;
				  user_param->is_dest_mac = ON;
				  if(parse_mac_from_str(optarg, user_param->dest_mac)) {
					free(duplicates_checker);
					return FAILURE;
				  } break;
			case 'J':
				  user_param->is_old_raw_eth_param = 1;
				  user_param->is_server_ip = ON;
				  server_ip = optarg;
				  break;
			case 'j':
				  user_param->is_old_raw_eth_param = 1;
				  user_param->is_client_ip = ON;
				  client_ip = optarg;
				  break;
			case 'K':
				  user_param->is_old_raw_eth_param = 1;
				  user_param->is_server_port = ON;
				  CHECK_VALUE(user_param->server_port,int,"Server Port",not_int_ptr);
				  if(OFF == check_if_valid_udp_port(user_param->server_port)) {
					  fprintf(stderr," Invalid server UDP port\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'k':
				  user_param->is_old_raw_eth_param = 1;
				  user_param->is_client_port = ON;
				  CHECK_VALUE(user_param->client_port,int,"Client Port",not_int_ptr);
				  if(OFF == check_if_valid_udp_port(user_param->client_port)) {
					  fprintf(stderr," Invalid client UDP port\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'Y':
				  user_param->is_ethertype = ON;
				  if (parse_ethertype_from_str(optarg, &user_param->ethertype)) {
					  fprintf(stderr, " Invalid ethertype value\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'w':
				  user_param->is_limit_bw = ON;
				  user_param->limit_bw = strtof(optarg,NULL);
				  if (user_param->limit_bw < 0) {
					  fprintf(stderr, " Invalid Minimum BW Limit\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'y':
				  user_param->is_limit_msgrate = ON;
				  user_param->limit_msgrate = strtof(optarg,NULL);
				  if (user_param->limit_msgrate < 0) {
					  fprintf(stderr, " Invalid Minimum msgRate Limit\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'W':
				  if (counters_alloc(optarg, &user_param->counter_ctx)) {
					  fprintf(stderr, "Failed to parse the performance counter list\n");
					  free(duplicates_checker);
					  return FAILURE;
				  }
				  break;
			case 'P': user_param->machine = CLIENT; break;
			case 'Z': user_param->machine = SERVER; break;
			case 'v': user_param->mac_fwd = ON; break;
			case 'G':
				fprintf(stderr, "RSS isn't supported\n");
				free(duplicates_checker);
				return FAILURE;
			case 0: /* required for long options to work. */
				#ifdef HAVE_HNSDV
				if (congest_type_flag) {
					set_congest_type(&user_param->congest_type, optarg);
					congest_type_flag = 0;
				}
				#endif
				if (pkey_flag) {
					CHECK_VALUE(user_param->pkey_index,int,"Pkey index",not_int_ptr);
					pkey_flag = 0;
				}
				if (rate_limit_flag) {
					GET_STRING(user_param->rate_limit_str ,strdupa(optarg));
					user_param->rate_limit = atof(optarg);
					if (user_param->rate_limit <= 0) {
						fprintf(stderr, " Rate limit must be non-negative floating point number\n");
						free(duplicates_checker);
						return FAILURE;
					}
					/* if not specified, choose HW rate limiter as default */
					if (user_param->rate_limit_type == DISABLE_RATE_LIMIT)
						user_param->rate_limit_type = HW_RATE_LIMIT;

					rate_limit_flag = 0;
				}
				if (burst_size_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->burst_size,int,"Burst size",not_int_ptr);
					burst_size_flag = 0;
				}
				if (typical_pkt_size_flag) {
					CHECK_VALUE_IN_RANGE(user_param->typical_pkt_size,int,0,0xFFFF,"Typical pkt size",not_int_ptr);
					typical_pkt_size_flag = 0;
				}
				if (rate_units_flag) {
					if (strcmp("M",optarg) == 0) {
						user_param->rate_units = MEGA_BYTE_PS;
					} else if (strcmp("g",optarg) == 0) {
						user_param->rate_units = GIGA_BIT_PS;
					} else if (strcmp("p",optarg) == 0) {
						user_param->rate_units = PACKET_PS;
					} else {
						fprintf(stderr, " Invalid rate limit units. Please use M,g or p\n");
						free(duplicates_checker);
						return FAILURE;
					}
					rate_units_flag = 0;
				}
				if (rate_limit_type_flag) {
					user_param->is_rate_limit_type = 1;
					if(strcmp("SW",optarg) == 0)
						user_param->rate_limit_type = SW_RATE_LIMIT;
					else if(strcmp("HW",optarg) == 0)
						user_param->rate_limit_type = HW_RATE_LIMIT;
					else if(strcmp("PP",optarg) == 0)
						user_param->rate_limit_type = PP_RATE_LIMIT;
					else {
						fprintf(stderr, " Invalid rate limit type flag. Please use HW, SW or PP.\n");
						free(duplicates_checker);
						return FAILURE;
					}
					rate_limit_type_flag = 0;
				}
				if (verbosity_output_flag) {
					if (strcmp("bandwidth",optarg) == 0) {
						user_param->output = OUTPUT_BW;
					} else if (strcmp("message_rate",optarg) == 0) {
						user_param->output = OUTPUT_MR;
					} else if (strcmp("latency",optarg) == 0) {
						user_param->output = OUTPUT_LAT;
					} else {
						fprintf(stderr, " Invalid verbosity level output flag. Please use bandwidth, latency, message_rate\n");
						free(duplicates_checker);
						return FAILURE;
					}
					verbosity_output_flag = 0;
				}
				if (latency_gap_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->latency_gap,int,"Latency gap time",not_int_ptr);
					latency_gap_flag = 0;
				}
				if (odp_flag) {
					user_param->use_odp = 1;
				}
				/* We statically define memory type options so check if requested option is actually supported. */
				if (((use_cuda_flag || use_cuda_bus_id_flag) && !cuda_memory_supported()) ||
				    (use_cuda_dmabuf_flag && !cuda_memory_dmabuf_supported()) ||
				    ((use_supa_flag || use_supa_bus_id_flag) && !supa_memory_supported()) ||
				    (use_supa_dmabuf_flag && !supa_memory_dmabuf_supported()) ||
				    ((use_musa_flag || use_musa_bus_id_flag) && !musa_memory_supported()) ||
				    (use_musa_dmabuf_flag && !musa_memory_dmabuf_supported()) ||
				    ((use_rocm_flag || use_rocm_bus_id_flag) && !rocm_memory_supported()) ||
				    (use_rocm_dmabuf_flag && !rocm_memory_dmabuf_supported()) ||
				    (use_ze_flag && !ze_memory_supported()) ||
				    (use_neuron_flag && !neuron_memory_supported()) ||
				    (use_neuron_dmabuf_flag && !neuron_memory_dmabuf_supported()) ||
				    (use_hl_flag && !hl_memory_supported()) ||
				    (use_mlu_flag && !mlu_memory_supported()) ||
				    (use_mlu_dmabuf_flag && !mlu_memory_dmabuf_supported()) ||
				    (use_opencl_flag && !opencl_memory_supported()) ||
				    (use_ib_dm_dmabuf_flag && !dm_memory_dmabuf_supported()) ||
				    (use_system_dmabuf_flag && !system_dmabuf_memory_supported())) {
					printf(" Unsupported memory type\n");
					return FAILURE;
				}
				if(use_data_direct_flag && !data_direct_supported()){
					printf(" Data Direct is not supported\n");
					return FAILURE;
				}
				/* Memory types are mutually exclucive, make sure we were not already asked to use a different memory type. */
				if (user_param->memory_type != MEMORY_HOST &&
				    (mmap_file_flag || use_mlu_flag || use_neuron_flag || use_hl_flag ||
						use_ib_dm_dmabuf_flag || use_system_dmabuf_flag ||
					 (use_ze_flag && user_param->memory_type != MEMORY_ZE) ||
					 ((use_rocm_flag || use_rocm_bus_id_flag) && user_param->memory_type != MEMORY_ROCM) ||
					 ((use_musa_flag || use_musa_bus_id_flag) && user_param->memory_type != MEMORY_MUSA) ||
				     ((use_supa_flag || use_supa_bus_id_flag) && user_param->memory_type != MEMORY_SUPA) ||
				     ((use_cuda_flag || use_cuda_bus_id_flag) && user_param->memory_type != MEMORY_CUDA))) {
					fprintf(stderr, " Can't use multiple memory types\n");
					return FAILURE;
				}
				if (use_cuda_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->cuda_device_id,int,"CUDA device",not_int_ptr);
					user_param->memory_type = MEMORY_CUDA;
					user_param->memory_create = cuda_memory_create;
					use_cuda_flag = 0;
				}
				if (use_cuda_bus_id_flag) {
					user_param->cuda_device_bus_id = strdup(optarg);
					printf("Got PCIe address of: %s\n", user_param->cuda_device_bus_id);
					user_param->memory_type = MEMORY_CUDA;
					user_param->memory_create = cuda_memory_create;
					use_cuda_bus_id_flag = 0;
				}
				if (use_cuda_dmabuf_flag) {
					user_param->use_cuda_dmabuf = 1;
					use_cuda_dmabuf_flag = 0;
				}
				if (use_data_direct_flag) {
				    user_param->use_data_direct = 1;
				    use_data_direct_flag = 0;
				}
				if (use_cuda_pcie_mapping_flag) {
					user_param->use_cuda_pcie_mapping = 1;
					use_cuda_pcie_mapping_flag = 0;
				}
				if (cuda_mem_type_flag) {
					user_param->cuda_mem_type = strtol(optarg,NULL,0);
					if (user_param->memory_type != MEMORY_CUDA) {
						fprintf(stderr, "CUDA MEM TYPE cannot be used without CUDA\n");
						free(duplicates_checker);
						return FAILURE;
					}
					if (user_param->cuda_mem_type < CUDA_MEM_DEVICE || user_param->cuda_mem_type >= CUDA_MEM_TYPES) {
						fprintf(stderr, "invalid CUDA memory type %d\n", user_param->cuda_mem_type);
						free(duplicates_checker);
						return FAILURE;
					}
					if ((user_param->cuda_mem_type == CUDA_MEM_MALLOC ||
					    user_param->cuda_mem_type == CUDA_MEM_MANAGED) &&
					    (!user_param->use_odp || user_param->use_cuda_dmabuf)) {
						fprintf(stderr, "CUDA Memory type is not supported with no odp MR or with dmabuf\n");
						free(duplicates_checker);
						return FAILURE;
					}
					cuda_mem_type_flag = 0;
				}
				if (use_supa_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->supa_device_id,int,"SUPA device",not_int_ptr);
					user_param->memory_type = MEMORY_SUPA;
					user_param->memory_create = supa_memory_create;
					use_supa_flag = 0;
				}
				if (use_supa_bus_id_flag) {
					user_param->supa_device_bus_id = strdup(optarg);
					printf("Got PCIe address of: %s\n", user_param->supa_device_bus_id);
					user_param->memory_type = MEMORY_SUPA;
					user_param->memory_create = supa_memory_create;
					use_supa_bus_id_flag = 0;
				}
				if (use_supa_dmabuf_flag) {
					user_param->use_supa_dmabuf = 1;
					use_supa_dmabuf_flag = 0;
				}
				if (use_musa_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->musa_device_id,int,"MUSA device",not_int_ptr);
					user_param->memory_type = MEMORY_MUSA;
					user_param->memory_create = musa_memory_create;
					use_musa_flag = 0;
				}
				if (use_musa_bus_id_flag) {
					user_param->musa_device_bus_id = strdup(optarg);
					printf("Got PCIe address of: %s\n", user_param->musa_device_bus_id);
					user_param->memory_type = MEMORY_MUSA;
					user_param->memory_create = musa_memory_create;
					use_musa_bus_id_flag = 0;
				}
				if (use_musa_dmabuf_flag) {
					user_param->use_musa_dmabuf = 1;
					use_musa_dmabuf_flag = 0;
				}
				if (use_musa_pcie_mapping_flag) {
					user_param->use_musa_pcie_mapping = 1;
					use_musa_pcie_mapping_flag = 0;
				}
				if (use_rocm_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->rocm_device_id,int,"ROCm device",not_int_ptr);
					user_param->memory_type = MEMORY_ROCM;
					user_param->memory_create = rocm_memory_create;
					use_rocm_flag = 0;
				}
				if (use_rocm_bus_id_flag) {
					user_param->rocm_device_bus_id = strdup(optarg);
					printf("Got PCIe address of: %s\n", user_param->rocm_device_bus_id);
					user_param->memory_type = MEMORY_ROCM;
					user_param->memory_create = rocm_memory_create;
					use_rocm_bus_id_flag = 0;
				}
				if (use_ze_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->ze_device_id,int,"Level Zero device",not_int_ptr);
					user_param->memory_type = MEMORY_ZE;
					user_param->memory_create = ze_memory_create;
					use_ze_flag = 0;
				}
				if (use_rocm_dmabuf_flag) {
					user_param->use_rocm_dmabuf = 1;
					use_rocm_dmabuf_flag = 0;
				}
				if (use_neuron_flag) {
					user_param->neuron_core_id = strtol(optarg, NULL, 0);
					if (user_param->neuron_core_id < 0) {
						fprintf(stderr, "Invalid Neuron Core ID %d\n", user_param->neuron_core_id);
						return FAILURE;
					}
					user_param->memory_type = MEMORY_NEURON;
					user_param->memory_create = neuron_memory_create;
					use_neuron_flag = 0;
				}
				if (use_neuron_dmabuf_flag) {
					user_param->use_neuron_dmabuf = 1;
					use_neuron_dmabuf_flag = 0;
				}
				if (use_hl_flag) {
					user_param->hl_device_bus_id = strdup(optarg);
					user_param->memory_type = MEMORY_HL;
					user_param->memory_create = hl_memory_create;
					use_hl_flag = 0;
				}

				if (use_mlu_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->mlu_device_id,int,"MLU device",not_int_ptr);
					user_param->memory_type = MEMORY_MLU;
					user_param->memory_create = mlu_memory_create;
					use_mlu_flag = 0;
				}
				if (use_mlu_dmabuf_flag) {
					user_param->use_mlu_dmabuf = 1;
					use_mlu_dmabuf_flag = 0;
				}

				if (use_opencl_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->opencl_device_id,int,"OPENCL device",not_int_ptr);
					if (!user_param->use_odp) {
						fprintf(stderr, "OPENCL flag is only supported for ODP MR\n");
						free(duplicates_checker);
						return FAILURE;
					}
					user_param->memory_type = MEMORY_OPENCL;
					user_param->memory_create = opencl_memory_create;
					use_opencl_flag = 0;
				}
				if (opencl_platform_id_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->opencl_platform_id,int,"OPENCL Platform ID",not_int_ptr);
					if (user_param->memory_type != MEMORY_OPENCL) {
						fprintf(stderr, "OpenCL platform ID cannot be used without OpenCL device\n");
						free(duplicates_checker);
						return FAILURE;
					}
					opencl_platform_id_flag = 0;
				}
				if (use_ib_dm_dmabuf_flag) {
					user_param->dm_ib_devname = strdup(optarg);
					user_param->use_ib_dm_dmabuf = 1;
					user_param->memory_type = MEMORY_DM;
					user_param->memory_create = dm_memory_create;
					use_ib_dm_dmabuf_flag = 0;
				}
				if (use_cc_unprotected_flag) {
					user_param->use_cc_unprotected = 1;
					use_cc_unprotected_flag = 0;
				}
				if (use_system_dmabuf_flag) {
					user_param->use_system_dmabuf = 1;
					user_param->memory_type = MEMORY_SYSTEM_DMABUF;
					user_param->memory_create = system_dmabuf_memory_create;
					use_system_dmabuf_flag = 0;
				}
				if (gpu_touch_flag) {
					if (!cuda_gpu_touch_supported()) {
						fprintf(stderr, "GPU touch is not supported\n");
						free(duplicates_checker);
						return FAILURE;
					}

					if (user_param->memory_type != MEMORY_CUDA &&
					    user_param->memory_type != MEMORY_OPENCL) {
						fprintf(stderr, "GPU touch is not supported for this MEMORY_TYPE\n");
						free(duplicates_checker);
						return FAILURE;
					}

					if (!user_param->use_odp) {
						fprintf(stderr, "GPU touch is only supported for ODP MR\n");
						free(duplicates_checker);
						return FAILURE;
					}

					if (strcmp("ONCE", optarg) == 0 || strcmp("once", optarg) == 0)
						user_param->gpu_touch = GPU_TOUCH_ONCE;
					else if (strcmp("INFINITE", optarg) == 0 || strcmp("infinite", optarg) == 0)
						user_param->gpu_touch = GPU_TOUCH_INFINITE;
					else {
						fprintf(stderr," Unsupported value for gpu_touch\n");
						free(duplicates_checker);
						return FAILURE;
					}
					gpu_touch_flag = 0;
				}
				if (flow_label_flag) {
					if (parse_flow_label_from_str(user_param, optarg)) {
						return FAILURE;
					}
					flow_label_flag = 0;
				}
				if (retry_count_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->retry_count,int,"Retry Count",not_int_ptr);
					retry_count_flag = 0;
				}
				if (mmap_file_flag) {
					user_param->mmap_file = strdup(optarg);
					user_param->memory_type = MEMORY_MMAP;
					user_param->memory_create = mmap_memory_create;
					mmap_file_flag = 0;
				}
				if (out_json_file_flag) {
					user_param->out_json_file_name = strdup(optarg);
					out_json_file_flag = 0;
				}
				if (qp_histogram_interval_flag) {
					CHECK_VALUE_POSITIVE(
					user_param->qp_histogram_interval_ms,
					    unsigned int, "Histogram interval",
					    not_int_ptr);
					qp_histogram_interval_flag = 0;
					qp_histogram_aux_given = 1;
				}
				if (qp_histogram_core_flag) {
					CHECK_VALUE_NON_NEGATIVE(
						user_param->qp_histogram_core,
						int, "QP histogram CPU",
							 not_int_ptr);
					qp_histogram_core_flag = 0;
					qp_histogram_aux_given = 1;
				}
				if (qp_histogram_file_flag) {
					user_param->qp_histogram_file =
						strdup(optarg);
					qp_histogram_file_flag = 0;
					qp_histogram_aux_given = 1;
				}
				if (mmap_offset_flag) {
					CHECK_VALUE(user_param->mmap_offset,unsigned long,"mmap offset",not_int_ptr);
					mmap_offset_flag = 0;
				}
				if (mr_iova_flag) {
					char *end;

					/* strtoull() accepts leading whitespace and a sign, so "-1" would parse as UINT64_MAX */
					errno = 0;
					user_param->mr_iova = strtoull(optarg, &end, 0);
					if (optarg[0] < '0' || optarg[0] > '9' || errno || *end != '\0') {
						fprintf(stderr, " Invalid --mr_iova value: %s\n", optarg);
						free(duplicates_checker);
						return FAILURE;
					}
					user_param->use_mr_iova = 1;
					mr_iova_flag = 0;
				}
				if (dlid_flag) {
					CHECK_VALUE(user_param->dlid,uint16_t,"dlid",not_int_ptr);
					dlid_flag = 0;
				}
				if (tclass_flag) {
					CHECK_VALUE(user_param->traffic_class,uint16_t,"traffic class",not_int_ptr);
					tclass_flag = 0;
				}
				if (wait_destroy_flag) {
					CHECK_VALUE(user_param->wait_destroy,uint32_t,"wait_destroy",not_int_ptr);
					wait_destroy_flag = 0;
				}
				if (flows_flag) {
					CHECK_VALUE(user_param->flows,uint16_t,"flows",not_int_ptr);
					if (user_param->flows == 0) {
						fprintf(stderr, "Invalid flows value. Please set a positive number\n");
						free(duplicates_checker);
						return FAILURE;
					}
					flows_flag = 0;
				}
				if (flows_burst_flag) {
					CHECK_VALUE(user_param->flows_burst,uint16_t,"flows burst",not_int_ptr);
					if (user_param->flows_burst == 0) {
						fprintf(stderr, "Invalid burst flow value. Please set a positive number\n");
						free(duplicates_checker);
						return FAILURE;
					}
					flows_burst_flag = 0;
				}
				if (force_link_flag) {
					user_param->link_type = str_link_layer(optarg);
					if (user_param->link_type == LINK_FAILURE) {
						fprintf(stderr, "Invalid link layer value should be IB or ETHERNET.\n");
						free(duplicates_checker);
						return FAILURE;
					}
					force_link_flag = 0;
				}
				if (remote_mac_flag) {
					user_param->is_new_raw_eth_param = 1;
					user_param->is_dest_mac = 1;
					if(parse_mac_from_str(optarg, user_param->remote_mac))
					{
						free(duplicates_checker);
						return FAILURE;
					}
					remote_mac_flag = 0;
				}
				if (local_mac_flag) {
					user_param->is_new_raw_eth_param = 1;
					user_param->is_source_mac = 1;
					if(parse_mac_from_str(optarg, user_param->local_mac)) {
						free(duplicates_checker);
						return FAILURE;
					}
					local_mac_flag = 0;
				}
				if (remote_ip_flag) {
					user_param->is_new_raw_eth_param = 1;
					user_param->is_client_ip = 1;
					remote_ip = optarg;
					remote_ip_flag = 0;
				}
				if (local_ip_flag) {
					user_param->is_new_raw_eth_param = 1;
					user_param->is_server_ip = 1;
					local_ip = optarg;
					local_ip_flag = 0;
				}
				if (source_ip_flag) {
					user_param->has_source_ip = 1;
					GET_STRING(user_param->source_ip, strdupa(optarg));
					source_ip_flag = 0;
				}
				if (payload_flag){
					user_param->has_payload_modification = 1;
					GET_STRING(user_param->payload_file_path, strdupa(optarg));
					payload_flag = 0;
				}
				if (remote_port_flag) {
					user_param->is_new_raw_eth_param = 1;
					user_param->is_client_port = 1;
					CHECK_VALUE(user_param->remote_port,int,"remote port",not_int_ptr);
					if(OFF == check_if_valid_udp_port(user_param->remote_port)) {
						fprintf(stderr," Invalid remote UDP port\n");
						free(duplicates_checker);
						return FAILURE;
					}
					remote_port_flag = 0;
				}
				if (local_port_flag) {
					user_param->is_new_raw_eth_param = 1;
					user_param->is_server_port = 1;
					CHECK_VALUE(user_param->local_port,int,"local port",not_int_ptr);
					if(OFF == check_if_valid_udp_port(user_param->local_port)) {
						fprintf(stderr," Invalid local UDP port\n");
						free(duplicates_checker);
						return FAILURE;
					}
					local_port_flag = 0;
				}
				if (reply_every_flag) {
					CHECK_VALUE(user_param->reply_every,uint32_t,"reply_every",not_int_ptr);
					reply_every_flag = 0;
				}
				if (vlan_pcp_flag) {
					// cppcheck-suppress unsignedLessThanZero
					CHECK_VALUE_IN_RANGE_UNS(user_param->vlan_pcp,uint32_t,0,8,"VLAN PCP",not_int_ptr);
					user_param->vlan_en = ON;
					vlan_pcp_flag = 0;
				}
				if (recv_post_list_flag) {
					CHECK_VALUE_POSITIVE(user_param->recv_post_list,int,"Receive Post List size",not_int_ptr);
					recv_post_list_flag = 0;
				}
				#ifdef HAVE_AES_XTS
				if (aes_xts_flag) {
					user_param->aes_xts = 1;
				}
				if (encrypt_on_tx_flag) {
					user_param->encrypt_on_tx = 1;
				}
				if (sig_before_flag) {
					user_param->sig_before = 1;
				}
				if (aes_block_size_flag) {
					CHECK_VALUE(user_param->aes_block_size,uint16_t,"aes_block_size",not_int_ptr);
					aes_block_size_flag = 0;
				}
				if (data_enc_keys_number_flag) {
					CHECK_VALUE(user_param->data_enc_keys_number,uint16_t,"data_enc_keys_number",not_int_ptr);
					data_enc_keys_number_flag = 0;
				}
				if (kek_path_flag) {
					GET_STRING(user_param->kek_path, strdupa(optarg));
					kek_path_flag = 0;
				}
				if (data_enc_key_app_path_flag) {
					GET_STRING(user_param->data_enc_key_app_path, strdupa(optarg));
					data_enc_key_app_path_flag = 0;
				}
				if (credentials_path_flag) {
					GET_STRING(user_param->credentials_path, strdupa(optarg));
					credentials_path_flag = 0;
				}
				#endif
				#ifdef HAVE_DCS
				if (log_dci_streams_flag) {
					CHECK_VALUE(user_param->log_dci_streams,uint16_t,"log_dci_streams",not_int_ptr);
					log_dci_streams_flag = 0;
				}
				if (log_active_dci_streams_flag) {
					CHECK_VALUE(user_param->log_active_dci_streams,uint16_t,"log_active_dci_streams",not_int_ptr);
					log_active_dci_streams_flag = 0;
					log_active_dci_streams_flag_was_ever_set = 1;
				}
				#endif
				if (use_write_with_imm_flag) {
					if ((user_param->tst != LAT && user_param->tst != BW) || user_param->verb != WRITE) {
						fprintf(stderr, "Write_with_imm can only be used with write_lat and write_bw tests\n");
						return FAILURE;
					}
					user_param->verb = WRITE_IMM;
					use_write_with_imm_flag = 0;
				}
				if (use_send_with_imm_flag) {
					if ((user_param->tst != LAT && user_param->tst != BW) || user_param->verb != SEND) {
						fprintf(stderr, "Send_with_imm can only be used with send_lat and send_bw tests\n");
						return FAILURE;
					}
					user_param->verb = SEND_IMM;
					use_send_with_imm_flag = 0;
				}
				if (validation_fill_flag) {

					int i, fill_array_size = GET_ARRAY_SIZE(validationFillStr);
					for (i = 1; i < fill_array_size; i++) {
						if (strcmp(validationFillStr[i],optarg) == 0) {
							user_param->validation_fill = i;
							break;
						}
					}

					if (i == fill_array_size) {
						fprintf(stderr, " Invalid data validation fill. Please use random, serial or pattern.\n");
						return FAILURE;
					}

					validation_fill_flag = 0;
				}
				if (data_validation_flag) {
					if (optarg == NULL) {
						if (optind < argc && (strcmp(argv[optind], "sync") == 0 || strcmp(argv[optind], "async") == 0)) {
							fprintf(stderr, " The data validation kind must be given with '=': --data_validation=async or --data_validation=sync.\n");
							return FAILURE;
						}
						user_param->data_validation = VALIDATION_ASYNC;
					} else if (strcmp(optarg, "async") == 0) {
						user_param->data_validation = VALIDATION_ASYNC;
					} else if (strcmp(optarg, "sync") == 0) {
						user_param->data_validation = VALIDATION_SYNC;
					} else {
						fprintf(stderr, " Invalid data validation kind. Please use async or sync.\n");
						return FAILURE;
					}
					data_validation_flag = 0;
				}
				if (data_start_value_flag) {
					user_param->data_start_value = (uint32_t)strtoul(optarg, NULL, 10);
					data_start_value_flag = 0;
				}
				if (dump_full_buffers_flag) {
					user_param->dump_full_buffers = true;
					dump_full_buffers_flag = 0;
				}
				#ifdef HAVE_SRD_WITH_UNSOLICITED_WRITE_RECV
				if (unsolicited_write_flag) {
					user_param->use_unsolicited_write = 1;
					unsolicited_write_flag = 0;
				}
				#endif
				if (disable_dynamic_polling_flag) {
					user_param->dynamic_cqe_poll = OFF;
					disable_dynamic_polling_flag = 0;
				}

				if (cqe_poll_flag) {
					CHECK_VALUE_IN_RANGE(user_param->cqe_poll,uint16_t,1,65535,"CQE Poll",not_int_ptr);
					user_param->use_cqe_poll = ON;
					user_param->dynamic_cqe_poll = OFF;
					cqe_poll_flag = 0;
				}
				#ifdef HAVE_REG_MR_EX
				if (tph_mem_flag) {
					if (optarg) {
						if (strcasecmp(optarg, "volatile") == 0 || strcasecmp(optarg, "vm") == 0) {
							user_param->tph_mem_type = IBV_TPH_MEM_TYPE_VM;
						} else if (strcasecmp(optarg, "persistent") == 0 || strcasecmp(optarg, "pm") == 0) {
							user_param->tph_mem_type = IBV_TPH_MEM_TYPE_PM;
						} else {
							fprintf(stderr, "Invalid TPH memory type. Use 'volatile'/'vm' or 'persistent'/'pm'\n");
							free(duplicates_checker);
							return FAILURE;
						}
					}
					tph_mem_flag = 0;
				}
				if (cpu_id_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->cpu_id,int,"cpu_id",not_int_ptr);
					cpu_id_flag = 0;
				}
				if (processing_hints_flag) {
					CHECK_VALUE_IN_RANGE(user_param->processing_hints,int,0,3,"Processing Hints",not_int_ptr);
					processing_hints_flag = 0;
				}
				#endif
				#ifdef HAVE_SIG_OFFLOAD
				if (sig_offload_flag) {
					user_param->sig_offload = 1;
				}
				#endif
				if (pin_cores_flag) {
					if (parse_cpu_list(optarg, &user_param->cpu_affinity)) {
						free(duplicates_checker);
						return FAILURE;
					}
				pin_cores_flag = 0;
				}
				if (numa_node_flag) {
					CHECK_VALUE_NON_NEGATIVE(user_param->numa_node,int,"numa_node",not_int_ptr);
					numa_node_flag = 0;
				}
				break;
			default:
				  fprintf(stderr," Invalid Command or flag.\n");
				  fprintf(stderr," Please check command line and run again.\n\n");
				  usage(argv[0], user_param->verb, user_param->tst, user_param->connection_type);
				  if(user_param->connection_type == RawEth) {
					  usage_raw_ethernet(user_param->tst);
				  }
				  free(duplicates_checker);
				  return FAILURE;
		}

	}
	free(duplicates_checker);

	if (disable_numa_flag) {
		user_param->disable_numa = 1;
	}

	if (!disable_numa_flag && user_param->numa_node < 0 && CPU_COUNT(&user_param->cpu_affinity) == 0) {
		cpu_set_t cur;
		if (sched_getaffinity(0, sizeof(cpu_set_t), &cur) == 0) {
			long online = sysconf(_SC_NPROCESSORS_ONLN);
			if (online > 0 && CPU_COUNT(&cur) < online)
				user_param->disable_numa = 1;
		}
	}

#ifdef HAVE_DCS
	if (!log_active_dci_streams_flag_was_ever_set) {
		user_param->log_active_dci_streams = user_param->log_dci_streams;
	}
#endif
	if (tcp_flag) {
		user_param->tcp = 1;
	}
	if (run_inf_flag) {
		user_param->test_method = RUN_INFINITELY;
	}

	if (srq_flag) {
		user_param->use_srq = 1;
	}

	#ifdef HAVE_TD_API
	if (no_lock_flag) {
		user_param->no_lock = 1;
	}
	#endif

	#ifdef HAVE_OOO_RECV_WRS
	if (no_enhanced_reorder_flag) {
		user_param->no_enhanced_reorder = 1;
	}
	#endif

	if (connectionless_flag) {
		user_param->connectionless = 1;
	}

	if (data_validation_debug_flag) {
		user_param->data_validation_debug = 1;
		data_validation_debug_flag = 0;
	}

	if (use_null_mr_flag) {
		user_param->use_null_mr = 1;
	}

	if (report_fmt_flag) {
		user_param->report_fmt = GBS;
	}

	if (dont_xchg_versions_flag) {
		user_param->dont_xchg_versions = 1;
	}

	if (disable_pcir_flag) {
		user_param->disable_pcir = 1;
	}

	if (report_both_flag) {
		user_param->report_both = 1;
	}

	if (is_reversed_flag) {
		user_param->is_reversed = 1;
	}

	if (cpu_util_flag) {
		user_param->cpu_util = 1;
	}

	if (out_json_flag) {
		user_param->out_json = 1;
	}

	if (qp_histogram_flag) {
		user_param->qp_histogram = ON;
		qp_histogram_flag = 0;
	}

	if (qp_histogram_full_flag) {
		user_param->qp_histogram_full = ON;
		qp_histogram_full_flag = 0;
		qp_histogram_aux_given = 1;
	}

	if (qp_histogram_aux_given && !user_param->qp_histogram) {
		fprintf(stderr,
			"QP histogram options require --qp-histogram\n");
		return FAILURE;
	}

	if (report_per_port_flag) {
		user_param->report_per_port = 1;
	}

	if (ipv6_flag) {
		user_param->ipv6 = 1;
	}

	if (ipv6_addr_flag) {
		user_param->ai_family = AF_INET6;
	}

	if (raw_ipv6_flag) {
		if (user_param->is_new_raw_eth_param) {
			if (user_param->is_server_ip) {
				if(1 != parse_ip6_from_str(local_ip,
							  (struct in6_addr *)&(user_param->local_ip6))) {
					fprintf(stderr," Invalid local IP address\n");
					return FAILURE;
				}
			}
			if (user_param->is_client_ip) {
				if(1 != parse_ip6_from_str(remote_ip,
							  (struct in6_addr *)&(user_param->remote_ip6))) {
					fprintf(stderr," Invalid remote IP address\n");
					return FAILURE;
				}
			}
		} else {
			if (user_param->is_server_ip) {
				if(1 != parse_ip6_from_str(server_ip,
							  (struct in6_addr *)&(user_param->server_ip6))) {
					fprintf(stderr," Invalid server IP address\n");
					return FAILURE;
				}
			}
			if (user_param->is_client_ip) {
				if(1 != parse_ip6_from_str(client_ip,
							  (struct in6_addr *)&(user_param->client_ip6))) {
					fprintf(stderr," Invalid client IP address\n");
					return FAILURE;
				}
			}
		}
		user_param->raw_ipv6 = 1;
	} else {
		if (user_param->is_new_raw_eth_param) {
			if (user_param->is_server_ip) {
				if(1 != parse_ip_from_str(local_ip,
							  &(user_param->local_ip))) {
					fprintf(stderr," Invalid local IP address\n");
					return FAILURE;
				}
			}
			if (user_param->is_client_ip) {
				if(1 != parse_ip_from_str(remote_ip,
							  &(user_param->remote_ip))) {
					fprintf(stderr," Invalid remote IP address\n");
					return FAILURE;
				}
			}
		} else {
			if (user_param->is_server_ip) {
				if(1 != parse_ip_from_str(server_ip,
							  &(user_param->server_ip))) {
					fprintf(stderr," Invalid server IP address\n");
					return FAILURE;
				}
			}
			if (user_param->is_client_ip) {
				if(1 != parse_ip_from_str(client_ip,
							  &(user_param->client_ip))) {
					fprintf(stderr," Invalid client IP address\n");
					return FAILURE;
				}
			}
		}
	}


	if(hugepages_flag) {
		user_param->use_hugepages = 1;
	}

	if(old_post_send_flag) {
		user_param->use_old_post_send = 1;
	}

	if (use_promiscuous_flag) {
		user_param->use_promiscuous = 1;
	}

	if (use_sniffer_flag) {
		user_param->use_sniffer = 1;
	}

	if (raw_mcast_flag) {
		user_param->raw_mcast = 1;
	}

	if (mr_per_qp_flag) {
		user_param->mr_per_qp = 1;
	}

	if (perform_warm_up_flag) {
		user_param->perform_warm_up = 1;
	}
	if (use_ooo_flag)
		user_param->use_ooo = 1;
	if(vlan_en) {
		user_param->vlan_en = ON;
		user_param->print_eth_func = &print_ethernet_vlan_header;
		vlan_en = 0;
	}
	/* Checked after parsing so the memory type option may come in any order. */
	if (user_param->use_cuda_dmabuf && user_param->memory_type != MEMORY_CUDA) {
		fprintf(stderr, "CUDA DMA-BUF cannot be used without CUDA\n");
		return FAILURE;
	}
	if (user_param->use_supa_dmabuf && user_param->memory_type != MEMORY_SUPA) {
		fprintf(stderr, "SUPA DMA-BUF cannot be used without SUPA\n");
		return FAILURE;
	}
	if (user_param->use_musa_dmabuf && user_param->memory_type != MEMORY_MUSA) {
		fprintf(stderr, "MUSA DMA-BUF cannot be used without MUSA\n");
		return FAILURE;
	}
	if (user_param->use_rocm_dmabuf && user_param->memory_type != MEMORY_ROCM) {
		fprintf(stderr, "ROCm DMA-BUF cannot be used without ROCm\n");
		return FAILURE;
	}
	if (user_param->use_neuron_dmabuf && user_param->memory_type != MEMORY_NEURON) {
		fprintf(stderr, "Neuron DMA-BUF cannot be used without Neuron device\n");
		return FAILURE;
	}
	if (user_param->use_mlu_dmabuf && user_param->memory_type != MEMORY_MLU) {
		fprintf(stderr, "MLU DMA-BUF cannot be used without MLU device\n");
		return FAILURE;
	}
	if(user_param->use_data_direct && !user_param->use_cuda_dmabuf){
		fprintf(stderr, " DMABUF must be enabled in order to use Data Direct \n");
		return FAILURE;
	}
	if (user_param->use_cuda_pcie_mapping && !user_param->use_cuda_dmabuf) {
		fprintf(stderr, " CUDA PCIe mapping requires DMA-BUF\n");
		return FAILURE;
	}
	if (user_param->use_musa_pcie_mapping && !user_param->use_musa_dmabuf) {
		fprintf(stderr, " MUSA PCIe mapping requires DMA-BUF\n");
		return FAILURE;
	}
	if (optind == argc - 1) {
		GET_STRING(user_param->servername,strdupa(argv[optind]));

	} else if (optind < argc) {
		fprintf(stderr," Invalid Command line. Please check command rerun \n");
		return 1;
	}

	if(user_param->connection_type != RawEth)
		user_param->machine = user_param->servername ? CLIENT : SERVER;

	/* fan-in addition */
	if (user_param->is_reversed) {
		if (user_param->machine == SERVER)
			user_param->machine = CLIENT;
		else
			user_param->machine = SERVER;
	}
	if (user_param->connection_type == RawEth && user_param->qp_histogram) {
		fprintf(stderr, "QP histogram is not supported for Raw "
			"Ethernet tests\n");
		return FAILURE;
	}
	set_raw_eth_parameters(user_param);
	force_dependecies(user_param);
	return 0;
}


/******************************************************************************
 *
 ******************************************************************************/
int check_link_and_mtu(struct ibv_context *context,struct perftest_parameters *user_param)
{
	user_param->transport_type = context->device->transport_type;

	if (set_link_layer(context, user_param) == FAILURE) {
		fprintf(stderr, " Couldn't set the link layer\n");
		return FAILURE;
	}

	if (user_param->link_type == IBV_LINK_LAYER_ETHERNET &&  user_param->gid_index == -1) {
		user_param->gid_index = 0;
	}

	if (user_param->connection_type == RawEth) {

		if (user_param->link_type != IBV_LINK_LAYER_ETHERNET) {
			fprintf(stderr, " Raw Etherent test can only run on Ethernet link! exiting ...\n");
			return FAILURE;
		}

		if (set_eth_mtu(user_param) != 0 ) {
			fprintf(stderr, " Couldn't set Eth MTU\n");
			return FAILURE;
		}
	} else {
		user_param->curr_mtu = set_mtu(context,user_param->ib_port,user_param->mtu);
	}

	if (user_param->dualport==ON) {

		if (user_param->link_type2 == IBV_LINK_LAYER_ETHERNET &&  user_param->gid_index2 == -1) {
			user_param->gid_index2 = 1;
		}
	}

	/* Compute Max inline size with pre found statistics values */
	ctx_set_max_inline(context,user_param);

	if (user_param->verb == READ || user_param->verb == ATOMIC || validation_is_async(user_param->data_validation))
		user_param->out_reads = ctx_set_out_reads(context,user_param);
	else
		user_param->out_reads = 1;

	if (user_param->connection_type == UD && user_param->size > MTU_SIZE(user_param->curr_mtu)) {

		if (user_param->test_method == RUN_ALL) {
			fprintf(stderr," Max msg size in UD is MTU %lu\n",MTU_SIZE(user_param->curr_mtu));
			fprintf(stderr," Changing to this MTU\n");
		}
		user_param->size = MTU_SIZE(user_param->curr_mtu);
	}

	/* checking msg size in raw ethernet */
	if (user_param->connection_type == RawEth){
		if (user_param->size > user_param->curr_mtu) {
			fprintf(stderr," Max msg size in RawEth is MTU %d\n",user_param->curr_mtu);
			fprintf(stderr," Changing msg size to this MTU\n");
			user_param->size = user_param->curr_mtu;
		} else if (user_param->size < RAWETH_MIN_MSG_SIZE) {
			printf(" Min msg size for RawEth is 64B - changing msg size to 64 \n");
			user_param->size = RAWETH_MIN_MSG_SIZE;
		}
	}

	if (user_param->pkey_index > 0)
		user_param->pkey_index = ctx_chk_pkey_index(context, user_param->pkey_index);

	return SUCCESS;
}


/******************************************************************************
 *
 ******************************************************************************/
int check_link(struct ibv_context *context,struct perftest_parameters *user_param)
{
	user_param->transport_type = context->device->transport_type;
	if (set_link_layer(context, user_param) == FAILURE){
		fprintf(stderr, " Couldn't set the link layer\n");
		return FAILURE;
	}

	if (user_param->link_type == IBV_LINK_LAYER_ETHERNET &&  user_param->gid_index == -1) {
		user_param->gid_index = 0;
	}

	if (user_param->connection_type == RawEth) {

		if (user_param->link_type != IBV_LINK_LAYER_ETHERNET) {
			fprintf(stderr, " Raw Etherent test can only run on Ethernet link! exiting ...\n");
			return FAILURE;
		}
	}

	/* in case of dual-port mode */
	if (user_param->dualport==ON) {
		if (user_param->link_type2 == IBV_LINK_LAYER_ETHERNET &&  user_param->gid_index2 == -1) {
			user_param->gid_index2 = 1;
		}
	}

	/* Compute Max inline size with pre found statistics values */
	ctx_set_max_inline(context,user_param);

	if (user_param->verb == READ || user_param->verb == ATOMIC || validation_is_async(user_param->data_validation))
		user_param->out_reads = ctx_set_out_reads(context,user_param);
	else
		user_param->out_reads = 1;

	if (user_param->pkey_index > 0)
		user_param->pkey_index = ctx_chk_pkey_index(context, user_param->pkey_index);

	return SUCCESS;
}

/******************************************************************************
 *
 ******************************************************************************/
void ctx_print_test_info(struct perftest_parameters *user_param)
{
	int temp = 0;

	if (user_param->output != FULL_VERBOSITY){
		usleep(1); /* Yield CPU to prevent interrupt starvation on the local socket before the test starts */
		return;
	}

	printf(RESULT_LINE);
	printf("                    ");
	printf("%s ",testsStr[user_param->verb]);

	if (user_param->verb == ATOMIC) {
		printf("%s ",atomicTypesStr[user_param->atomicType]);
	}

	if (user_param->tst == BW) {

		if (user_param->duplex) {
			printf("Bidirectional ");
		}

		if (user_param->post_list > 1) {
			printf("Post List ");
		}

		printf("BW ");

	} else if (user_param->tst == LAT) {
		printf("Latency ");
	}

	if (user_param->mac_fwd) {
		printf("forwarding ");
	}

	if (user_param->use_mcg)
		printf("Multicast ");

	printf("Test\n");

	if (user_param->use_event) {
		printf(" Test with events. Using %s_comp%d\n", user_param->ib_devname, user_param->eq_num);
	}

	if (user_param->use_mcg)
		printf(" MultiCast runs on UD!\n");

	printf(" Dual-port       : %s\t\tDevice         : %s\n", user_param->dualport ? "ON" : "OFF",user_param->ib_devname);
	printf(" Number of qps   : %d\t\tTransport type : %s\n", user_param->num_of_qps, transport_str(user_param->transport_type));
	printf(" Connection type : %s\t\tUsing SRQ      : %s\n", connStr[user_param->connection_type], user_param->use_srq ? "ON"  : "OFF");
	#ifdef HAVE_RO
	#ifdef HAVE_TD_API
	printf(" PCIe relax order: %s\t\tLock-free      : %s\n", user_param->disable_pcir ? "OFF"  : "ON", user_param->no_lock ? "ON" : "OFF");
	#else
	printf(" PCIe relax order: %s\t\tLock-free      : %s\n", user_param->disable_pcir ? "OFF"  : "ON", "Unsupported");
	#endif //HAVE_TD_API
	if ((check_pcie_relaxed_ordering_compliant() == false) &&
	    (user_param->disable_pcir == 0)) {
		printf(" WARNING: CPU is not PCIe relaxed ordering compliant.\n");
		printf(" WARNING: You should disable PCIe RO with `--disable_pcie_relaxed` for both server and client.\n");
	}
	#else
	#ifdef HAVE_TD_API
	printf(" PCIe relax order: %s\t\tLock-free      : %s\n", "Unsupported", user_param->no_lock ? "ON" : "OFF");
	#else
	printf(" PCIe relax order: %s\t\tLock-free	: %s\n", "Unsupported", "Unsupported");
	#endif //HAVE_TD_API
	#endif

	printf(" ibv_wr* API     : %s\t\tUsing Enhanced Reorder      : %s\n", user_param->use_old_post_send ? "OFF" : "ON", user_param->use_enhanced_reorder ? "ON" : "OFF");
	if (user_param->machine == CLIENT || user_param->duplex) {
		printf(" TX depth        : %d\n",user_param->tx_depth);
	}

	if (user_param->post_list > 1)
		printf(" Post List       : %d\n",user_param->post_list);
	if (user_param->recv_post_list > 1)
		printf(" Recv Post List  : %d\n", user_param->recv_post_list);

	if (has_recv_comp(user_param->verb) && (user_param->machine == SERVER || user_param->duplex)) {
		printf(" RX depth        : %d\n",user_param->rx_depth);
	}

	#ifdef HAVE_DCS
	if (user_param->log_dci_streams) {
		printf(" DCS num streams : %d\n",user_param->log_dci_streams);
	}
	if ( user_param->log_active_dci_streams) {
		printf(" DCS active num streams : %d\n",user_param->log_active_dci_streams);
	}
	#endif
	#ifdef HAVE_AES_XTS
	if(user_param->aes_xts){
		int aes_block_size_array [AES_XTS_BLOCK_ARRAY_SIZE] = {512, 520, 4048, 4096, 4160};

		printf(" Number of data encryption keys  : %d\n", user_param->data_enc_keys_number);
		printf(" Block Size      : %d\n", aes_block_size_array[user_param->aes_block_size]);
	}
	#endif

	if (user_param->tst == BW) {
		printf(" CQ Moderation   : %d\n", user_param->cq_mod);
		if (user_param->dynamic_cqe_poll == ON) {
			printf(" CQE Poll Batch  : Dynamic\n");
		} else {
			printf(" CQE Poll Batch  : %hu\n", user_param->cqe_poll);
		}
	}

	printf(" Mtu             : %lu[B]\n",user_param->connection_type == RawEth ? user_param->curr_mtu : MTU_SIZE(user_param->curr_mtu));
	printf(" Link type       : %s\n" ,link_layer_str(user_param->link_type));

	/* we use the receive buffer only for mac forwarding. */
	if (user_param->mac_fwd == ON)
		printf(" Buffer size     : %d[B]\n" ,user_param->buff_size/2);

	if (user_param->gid_index != DEF_GID_INDEX)
		printf(" GID index       : %d\n", user_param->gid_index);
	if ((user_param->dualport == ON) && (user_param->gid_index2 != DEF_GID_INDEX))
		printf(" GID index2      : %d\n", user_param->gid_index2);

	if (user_param->verb != READ && user_param->verb != ATOMIC)
		printf(" Max inline data : %d[B]\n",user_param->inline_size);

	else
		printf(" Outstand reads  : %d\n",user_param->out_reads);

	printf(" rdma_cm QPs	 : %s\n",qp_state[user_param->work_rdma_cm]);

	if (user_param->use_rdma_cm)
		temp = 1;

	if (rocm_memory_supported())
		printf(" Use ROCm memory : %s\n", user_param->memory_type == MEMORY_ROCM ? "ON" : "OFF");
	if (ze_memory_supported())
		printf(" Use Intel GPU (Level Zero) memory : %s\n", user_param->memory_type == MEMORY_ZE ? "ON" : "OFF");
	if (musa_memory_supported())
		printf(" Use MUSA memory : %s\n", user_param->memory_type == MEMORY_MUSA ? "ON" : "OFF");

	printf(" Data ex. method : %s",exchange_state[temp]);

	if (user_param->work_rdma_cm) {

		if (user_param->tos != DEF_TOS) {
			printf(" \tTOS    : %d",user_param->tos);
		}

		if (user_param->machine == SERVER) {
			putchar('\n');
			printf(RESULT_LINE);
			printf(" Waiting for client rdma_cm QP to connect\n");
			printf(" Please run the same command with the IB/RoCE interface IP");
		}
	}
	putchar('\n');

	if (user_param->numa_node >= 0)
		printf(" NUMA node       : %d\n", user_param->numa_node);

	printf(RESULT_LINE);

}

static float calc_cpu_util (struct perftest_parameters *user_param)
{
	long long ustat_diff, idle_diff;
	ustat_diff = user_param->cpu_util_data.ustat[1] - user_param->cpu_util_data.ustat[0];
	idle_diff = user_param->cpu_util_data.idle[1] - user_param->cpu_util_data.idle[0];

	if ((ustat_diff + idle_diff) != 0)
		return ((float)ustat_diff / (ustat_diff + idle_diff)) * 100;
	else
		return 0;
}

/*
 * Smallest (tcompleted[j] - tposted[i]) / (j - i + 1) over posted i <= j and
 * signalled j: a minimum-density segment problem, solved by binary search on
 * the answer t. A pair gives at most t iff
 * tcompleted[j] + (t + 1) * (n - j - 1) < tposted[i] + (t + 1) * (n - i),
 * so each step keeps a running max of the right side. Posts stamped after
 * tcompleted[j] are skipped, as their unsigned difference wraps around. Both
 * arrays are stamped in index order, so the posts left form a prefix that
 * only grows with j; a slot never stamped stays 0 and has no posts.
 */
static cycles_t find_opt_delta(struct perftest_parameters *user_param, int n, cycles_t delta)
{
	cycles_t *tcompleted = user_param->tcompleted;
	cycles_t *tposted = user_param->tposted;
	int post_list = user_param->post_list;
	int cq_mod = user_param->cq_mod;
	cycles_t lo = 0, l, best;
	int i, j, k, nj;

	/* Signalled j are every cq_mod-th one and the last one, n - 1. */
	nj = (n - 1) / cq_mod + 1;
	/* Pair (0, n - 1) bounds t, so (t + 1) * n cannot overflow. */
	delta = MIN(delta, (tcompleted[n - 1] - tposted[0]) / n);

	while (lo < delta) {
		l = lo + (delta - lo) / 2 + 1;
		best = 0;
		i = 0;
		for (k = 0; k < nj; k++) {
			j = MIN(k * cq_mod + cq_mod - 1, n - 1);
			for (; i <= j && tposted[i] <= tcompleted[j]; i += post_list)
				best = MAX(best, tposted[i] + l * (n - i));
			if (tcompleted[j] >= tposted[0] && best > tcompleted[j] + l * (n - j - 1))
				break;
		}
		if (k < nj)
			delta = l - 1;
		else
			lo = l;
	}
	return delta;
}

/******************************************************************************
 *
 ******************************************************************************/
void print_report_bw (struct perftest_parameters *user_param, struct bw_report_data *my_bw_rep)
{
	double cycles_to_units,sum_of_test_cycles;
	int location_arr;
	int opt_completed = 0;
	int opt_posted = 0;
	int run_inf_bi_factor;
	int num_of_qps = user_param->num_of_qps;
	long format_factor;
	uint64_t num_of_calculated_iters = user_param->iters;

	int free_my_bw_rep = 0;
	if (user_param->test_method == RUN_INFINITELY) {
		user_param->tcompleted[opt_posted]= get_cycles();
		/*
                 * cumulative iterations may reach maximum and restarts from 0
                 * then iters < last_iters
                 */
		num_of_calculated_iters = (uint64_t)(user_param->iters - user_param->last_iters);
	}

	cycles_t opt_delta, peak_up, peak_down,tsize;

	opt_delta = user_param->tcompleted[opt_posted] - user_param->tposted[opt_completed];

	if((user_param->connection_type == DC ||user_param->use_xrc) && user_param->duplex)
		num_of_qps /= 2;

	/* Find the peak bandwidth unless asked not to in command line */
	if (user_param->noPeak == OFF)
		opt_delta = find_opt_delta(user_param, num_of_calculated_iters * num_of_qps, opt_delta);

	cycles_to_units = get_cpu_mhz(user_param->cpu_freq_f) * 1000000;
	if ((cycles_to_units == 0 && !user_param->cpu_freq_f)) {
		fprintf(stderr,"Can't produce a report\n");
		exit(1);
	}

	run_inf_bi_factor = (user_param->duplex && user_param->test_method == RUN_INFINITELY) ? ((user_param->verb == SEND || user_param->verb == SEND_IMM) ? 1 : 2) : 1 ;
	tsize = run_inf_bi_factor * user_param->size;
	num_of_calculated_iters *= (user_param->test_type == DURATION) ? 1 : num_of_qps;
	location_arr = (user_param->noPeak) ? 0 : num_of_calculated_iters - 1;
	/* support in GBS format */
	format_factor = (user_param->report_fmt == MBS) ? 0x100000 : 125000000;

	sum_of_test_cycles = ((double)(user_param->tcompleted[location_arr] - user_param->tposted[0]));

	double bw_avg = ((double)tsize*num_of_calculated_iters * cycles_to_units) / (sum_of_test_cycles * format_factor);
	double msgRate_avg = ((double)num_of_calculated_iters * cycles_to_units * run_inf_bi_factor) / (sum_of_test_cycles * 1000000);

	double bw_avg_p1 = ((double)tsize*user_param->iters_per_port[0] * cycles_to_units) / (sum_of_test_cycles * format_factor);
	double msgRate_avg_p1 = ((double)user_param->iters_per_port[0] * cycles_to_units * run_inf_bi_factor) / (sum_of_test_cycles * 1000000);

	double bw_avg_p2 = ((double)tsize*user_param->iters_per_port[1] * cycles_to_units) / (sum_of_test_cycles * format_factor);
	double msgRate_avg_p2 = ((double)user_param->iters_per_port[1] * cycles_to_units * run_inf_bi_factor) / (sum_of_test_cycles * 1000000);

	peak_up = !(user_param->noPeak)*(cycles_t)tsize*(cycles_t)cycles_to_units;
	peak_down = (cycles_t)opt_delta * format_factor;

	if (my_bw_rep == NULL) {
		free_my_bw_rep = 1;
		ALLOCATE(my_bw_rep , struct bw_report_data , 1);
		memset(my_bw_rep, 0, sizeof(struct bw_report_data));
	}

	my_bw_rep->size = (unsigned long)user_param->size;
	my_bw_rep->iters = num_of_calculated_iters;
	my_bw_rep->bw_peak = (double)peak_up/peak_down;
	my_bw_rep->bw_avg = bw_avg;
	my_bw_rep->msgRate_avg = msgRate_avg;
	my_bw_rep->bw_avg_p1 = bw_avg_p1;
	my_bw_rep->msgRate_avg_p1 = msgRate_avg_p1;
	my_bw_rep->bw_avg_p2 = bw_avg_p2;
	my_bw_rep->msgRate_avg_p2 = msgRate_avg_p2;
	my_bw_rep->sl = user_param->sl;

	if (!user_param->duplex
	    || (has_recv_comp(user_param->verb) && user_param->test_type == DURATION)
	    || user_param->test_method == RUN_INFINITELY || user_param->connection_type == RawEth)
		print_full_bw_report(user_param, my_bw_rep, NULL);

	if (free_my_bw_rep == 1) {
		free(my_bw_rep);
	}
}

static void write_test_info_to_file(int out_json_fds, struct perftest_parameters *user_param)
{
	int temp = 0;
	dprintf(out_json_fds, "\"test_info\": {\n");
	dprintf(out_json_fds, "\"test\": \"%s_",testsStr[user_param->verb]);

	if (user_param->verb == ATOMIC) {
		dprintf(out_json_fds, "%s_",atomicTypesStr[user_param->atomicType]);
	}

	if (user_param->tst == BW) {
		if (user_param->duplex) {
			dprintf(out_json_fds, "Bidirectional_");
		}

		if (user_param->post_list > 1) {
			dprintf(out_json_fds, "Post_List_");
		}

		dprintf(out_json_fds, "BW_");

	} else if (user_param->tst == LAT) {
		dprintf(out_json_fds, "Latency_");
	}

	if (user_param->mac_fwd) {
		dprintf(out_json_fds, "forwarding_");
	}

	if (user_param->use_mcg)
		dprintf(out_json_fds, "Multicast_");

	dprintf(out_json_fds, "Test\",\n");

	if (user_param->use_event) {
		dprintf(out_json_fds, "\"Test with events\": \"Using_%s_comp%d\",\n", user_param->ib_devname, user_param->eq_num);
	}

	if (user_param->use_mcg)
		dprintf(out_json_fds, " \"MultiCast_runs\": \"on_UD\",\n");

	dprintf(out_json_fds, "\"Dual_port\": \"%s\",\n\"Device\": \"%s\",\n", user_param->dualport ? "ON" : "OFF",user_param->ib_devname);
	dprintf(out_json_fds, "\"Number_of_qps\": %d,\n\"Transport_type\": \"%s\",\n", user_param->num_of_qps, transport_str(user_param->transport_type));
	dprintf(out_json_fds, "\"Connection_type\": \"%s\",\n\"Using_SRQ\": \"%s\",\n", connStr[user_param->connection_type], user_param->use_srq ? "ON"  : "OFF");
	#ifdef HAVE_RO
	dprintf(out_json_fds, "\"PCIe_relax_order\": \"%s\",\n", user_param->disable_pcir ? "OFF"  : "ON");
	if ((check_pcie_relaxed_ordering_compliant() == false) &&
	    (user_param->disable_pcir == 0)) {
		dprintf(out_json_fds, "\"WARNING1\": \"CPU is not PCIe relaxed ordering compliant\",\n");
		dprintf(out_json_fds, "\"WARNING2\": \"You should disable PCIe RO with --disable_pcie_relaxed for both server and client\",\n");
	}
	#else
	dprintf(out_json_fds, " \"PCIe_relax_order\": \"%s\",\n", "Unsupported");
	#endif
	dprintf(out_json_fds, "\"ibv_wr_API\": \"%s\",\n", user_param->use_old_post_send ? "OFF" : "ON");
	if (user_param->machine == CLIENT || user_param->duplex) {
		dprintf(out_json_fds, "\"TX_depth\": %d,\n",user_param->tx_depth);
	}

	if (user_param->post_list > 1)
		dprintf(out_json_fds, "\"Post_List\": %d,\n",user_param->post_list);
	if (user_param->recv_post_list > 1)
		dprintf(out_json_fds, "\"Recv_Post_List\": %d,\n", user_param->recv_post_list);

	if (has_recv_comp(user_param->verb) && (user_param->machine == SERVER || user_param->duplex)) {
		dprintf(out_json_fds, "\"RX_depth\": %d,\n",user_param->rx_depth);
	}

	if (user_param->tst == BW) {
		dprintf(out_json_fds, "\"CQ_Moderation\": %d,\n",user_param->cq_mod);
	}

	dprintf(out_json_fds, "\"Mtu\": %lu,\n",user_param->connection_type == RawEth ? user_param->curr_mtu : MTU_SIZE(user_param->curr_mtu));
	dprintf(out_json_fds, "\"Link_type\": \"%s\",\n" ,link_layer_str(user_param->link_type));

	/* we use the receive buffer only for mac forwarding. */
	if (user_param->mac_fwd == ON)
		dprintf(out_json_fds, "\"Buffer_size\": %d,\n" ,user_param->buff_size/2);

	if (user_param->gid_index != DEF_GID_INDEX)
		dprintf(out_json_fds, "\"GID_index\": %d,\n", user_param->gid_index);
	if ((user_param->dualport == ON) && (user_param->gid_index2 != DEF_GID_INDEX))
		dprintf(out_json_fds, "\"GID_index2\": %d,\n", user_param->gid_index2);

	if (user_param->verb != READ && user_param->verb != ATOMIC)
		dprintf(out_json_fds, "\"Max_inline_data\": %d,\n",user_param->inline_size);

	else
		dprintf(out_json_fds, "\"Outstand_reads\": %d,\n",user_param->out_reads);

	dprintf(out_json_fds, "\"rdma_cm_QPs\": \"%s\",\n",qp_state[user_param->work_rdma_cm]);

	if (user_param->memory_type == MEMORY_CUDA)
		dprintf(out_json_fds, "\"cuda_device\": %d,\n",user_param->cuda_device_id);
	if (user_param->memory_type == MEMORY_SUPA)
		dprintf(out_json_fds, "\"supa_device\": %d,\n",user_param->supa_device_id);
	if (user_param->memory_type == MEMORY_MUSA)
		dprintf(out_json_fds, "\"musa_device\": %d,\n",user_param->musa_device_id);

	if (user_param->use_rdma_cm)
		temp = 1;

	dprintf(out_json_fds, "\"Use_ROCm_memory\": \"%s\",\n", user_param->memory_type == MEMORY_ROCM ? "ON" : "OFF");
	dprintf(out_json_fds, "\"Use_ZE_memory\": \"%s\",\n", user_param->memory_type == MEMORY_ZE ? "ON" : "OFF");
	dprintf(out_json_fds, "\"Use_MUSA_memory\": \"%s\",\n", user_param->memory_type == MEMORY_MUSA ? "ON" : "OFF");

	dprintf(out_json_fds, "\"Data_ex_method\": \"%s\"",exchange_state[temp]);

	if (user_param->work_rdma_cm) {

		if (user_param->tos != DEF_TOS) {
			dprintf(out_json_fds, ",\n\"TOS\": %d",user_param->tos);
		}

	}

	dprintf(out_json_fds, "\n},\n");
}

static void write_bw_report_to_file(int out_json_fd, struct perftest_parameters *user_param, int inc_accuracy,
		double bw_avg, double msgRate_avg, unsigned long size, int sl, uint64_t iters, double bw_peak) {

	dprintf(out_json_fd, "\"results\": {\n");

	if (user_param->output == OUTPUT_BW)
		dprintf(out_json_fd, "\"bw_avg\": %lf,\n", bw_avg);
	else if (user_param->output == OUTPUT_MR)
		dprintf(out_json_fd, "\"msgRate_avg\": %lf,\n", msgRate_avg);
	else if (user_param->raw_qos)
		dprintf(out_json_fd, REPORT_FMT_QOS_JSON, size, sl, iters, bw_peak, bw_avg, msgRate_avg);
	else
		dprintf(out_json_fd, inc_accuracy ? REPORT_FMT_EXT_JSON : REPORT_FMT_JSON,
								   size, iters, bw_peak, bw_avg, msgRate_avg);

	dprintf(out_json_fd, user_param->cpu_util_data.enable ?
							REPORT_EXT_CPU_UTIL_JSON : REPORT_EXT_JSON, calc_cpu_util(user_param));

	dprintf(out_json_fd, "}\n");
}

/******************************************************************************
 *
 ******************************************************************************/

void print_full_bw_report (struct perftest_parameters *user_param, struct bw_report_data *my_bw_rep, struct bw_report_data *rem_bw_rep)
{

	double bw_peak     = my_bw_rep->bw_peak;
	double bw_avg      = my_bw_rep->bw_avg;
	double bw_avg_p1      = my_bw_rep->bw_avg_p1;
	double bw_avg_p2      = my_bw_rep->bw_avg_p2;
	double msgRate_avg = my_bw_rep->msgRate_avg;
	double msgRate_avg_p1 = my_bw_rep->msgRate_avg_p1;
	double msgRate_avg_p2 = my_bw_rep->msgRate_avg_p2;
	int inc_accuracy = ((bw_avg < 0.1) && (user_param->report_fmt == GBS));

	if (rem_bw_rep != NULL) {
		bw_peak     += rem_bw_rep->bw_peak;
		bw_avg      += rem_bw_rep->bw_avg;
		bw_avg_p1      += rem_bw_rep->bw_avg_p1;
		bw_avg_p2      += rem_bw_rep->bw_avg_p2;
		msgRate_avg += rem_bw_rep->msgRate_avg;
		msgRate_avg_p1 += rem_bw_rep->msgRate_avg_p1;
		msgRate_avg_p2 += rem_bw_rep->msgRate_avg_p2;
	}

	if ((user_param->duplex && rem_bw_rep != NULL) ||  (!user_param->duplex && rem_bw_rep == NULL)
	    || (user_param->duplex && (user_param->verb == SEND || user_param->verb == SEND_IMM))) {
		/* Verify Limits */
		if ( ((user_param->is_limit_bw == ON )&& (user_param->limit_bw > bw_avg)) )
			user_param->is_bw_limit_passed |= 0;
		else
			user_param->is_bw_limit_passed |= 1;

		if ( (user_param->is_limit_msgrate) && (user_param->limit_msgrate > msgRate_avg) )
			user_param->is_msgrate_limit_passed |= 0;
		else
			user_param->is_msgrate_limit_passed |= 1;
	}

	if(user_param->out_json) {
		int out_json_fd = open_file_write(user_param->out_json_file_name);
		if(out_json_fd >= 0){
			dprintf(out_json_fd,"{\n");
			write_test_info_to_file(out_json_fd, user_param);
			write_bw_report_to_file(out_json_fd, user_param, inc_accuracy,
					bw_avg, msgRate_avg, my_bw_rep->size, my_bw_rep->sl, my_bw_rep->iters, bw_peak);
			dprintf(out_json_fd,"}\n");
			close(out_json_fd);
		}
	}

	if (user_param->output == OUTPUT_BW)
		printf("%lf\n",bw_avg);
	else if (user_param->output == OUTPUT_MR)
		printf("%lf\n",msgRate_avg);
	else if (user_param->raw_qos)
		printf( REPORT_FMT_QOS, my_bw_rep->size, my_bw_rep->sl, my_bw_rep->iters, bw_peak, bw_avg, msgRate_avg);
	else if (user_param->report_per_port)
		printf(REPORT_FMT_PER_PORT, my_bw_rep->size, my_bw_rep->iters, bw_peak, bw_avg, msgRate_avg, bw_avg_p1, msgRate_avg_p1, bw_avg_p2, msgRate_avg_p2);
	else
		printf( inc_accuracy ? REPORT_FMT_EXT : REPORT_FMT, my_bw_rep->size, my_bw_rep->iters, bw_peak, bw_avg, msgRate_avg);
	if (user_param->output == FULL_VERBOSITY) {
		fflush(stdout);
		fprintf(stdout, user_param->cpu_util_data.enable ? REPORT_EXT_CPU_UTIL : REPORT_EXT , calc_cpu_util(user_param));
	}
	if (user_param->counter_ctx) {
		counters_print(user_param->counter_ctx);
	}
}
/******************************************************************************
 *
 ******************************************************************************/
// cppcheck-suppress constParameter
static inline cycles_t get_median(int n, cycles_t delta[])
{
	if ((n - 1) % 2)
		return(delta[n / 2] + delta[n / 2 - 1]) / 2;
	else
		return delta[n / 2];
}

/******************************************************************************
 *
 ******************************************************************************/
static int cycles_compare(const void *aptr, const void *bptr)
{
	const cycles_t *a = aptr;
	const cycles_t *b = bptr;
	if (*a < *b) return -1;
	if (*a > *b) return 1;

	return 0;
}


void write_report_lat_to_file(int out_json_fd, struct perftest_parameters *user_param,
		double latency, double stdev, double average_sum, double average, double stdev_sum,
		int iters_99, int iters_99_9, double cycles_rtt_quotient, cycles_t *delta, int measure_cnt) // cppcheck-suppress constParameter
		{

	dprintf(out_json_fd, "\"results\": {\n");

	if (user_param->output == OUTPUT_LAT)
		dprintf(out_json_fd, "\"avg_lat\": %lf\n",average);
	else {
		dprintf(out_json_fd, REPORT_FMT_LAT_JSON,
				(unsigned long)user_param->size,
				user_param->iters,
				delta[0] / cycles_rtt_quotient,
				delta[measure_cnt] / cycles_rtt_quotient,
				latency,
				average,
				stdev,
				delta[iters_99] / cycles_rtt_quotient,
				delta[iters_99_9] / cycles_rtt_quotient);
		dprintf(out_json_fd, user_param->cpu_util_data.enable ?
		REPORT_EXT_CPU_UTIL_JSON : REPORT_EXT_JSON , calc_cpu_util(user_param));
	}

	dprintf(out_json_fd, "}\n");
}

/******************************************************************************
 *
 ******************************************************************************/
#define LAT_MEASURE_TAIL (2)
void print_report_lat (struct perftest_parameters *user_param)
{

	int i;
	int rtt_factor;
	double cycles_to_units, cycles_rtt_quotient;
	cycles_t median ;
	cycles_t *delta = NULL;
	const char* units;
	double latency, stdev, average_sum = 0 , average, stdev_sum = 0;
	int iters_99, iters_99_9;
	int measure_cnt;

	measure_cnt = (user_param->tst == LAT) ? user_param->iters - 1 : (user_param->iters) / user_param->reply_every;
	rtt_factor = (user_param->verb == READ || user_param->verb == ATOMIC) ? 1 : 2;
	ALLOCATE(delta, cycles_t, measure_cnt);

	if (user_param->r_flag->cycles) {
		cycles_to_units = 1;
		units = "cycles";
	} else {
		cycles_to_units = get_cpu_mhz(user_param->cpu_freq_f);
		units = "usec";
	}

	if (user_param->tst == LAT) {
		for (i = 0; i < measure_cnt; ++i) {
			delta[i] = user_param->tposted[i + 1] - user_param->tposted[i];
		}
	} else if (user_param->tst == LAT_BY_BW) {
		for (i = 0; i < measure_cnt; ++i) {
			delta[i] = user_param->tcompleted[i] - user_param->tposted[i];
		}
	}
	else {
		fprintf(stderr,"print report LAT is support in LAT and LAT_BY_BW tests only\n");
		exit(1);
	}

	cycles_rtt_quotient = cycles_to_units * rtt_factor;
	if (user_param->r_flag->unsorted) {
		printf("#, %s\n", units);
		for (i = 0; i < measure_cnt; ++i)
			printf("%d, %g\n", i + 1, delta[i] / cycles_rtt_quotient);
	}

	qsort(delta, measure_cnt, sizeof *delta, cycles_compare);
	measure_cnt = measure_cnt - LAT_MEASURE_TAIL;
	median = get_median(measure_cnt, delta);

	/* calcualte average sum on sorted array*/
	for (i = 0; i < measure_cnt; ++i)
		average_sum += (delta[i] / cycles_rtt_quotient);

	average = average_sum / measure_cnt;

	/* Calculate stdev by variance*/
	for (i = 0; i < measure_cnt; ++i) {
		int temp_var = average - (delta[i] / cycles_rtt_quotient);
		int pow_var = pow(temp_var, 2 );
		stdev_sum += pow_var;
	}

	if (user_param->r_flag->histogram) {
		printf("#, %s\n", units);
		for (i = 0; i < measure_cnt; ++i)
			printf("%d, %g\n", i + 1, delta[i] / cycles_rtt_quotient);
	}

	if (user_param->r_flag->unsorted || user_param->r_flag->histogram) {
		if (user_param->output == FULL_VERBOSITY) {
			printf(RESULT_LINE);
			printf("%s",(user_param->test_type == ITERATIONS) ? RESULT_FMT_LAT : RESULT_FMT_LAT_DUR);
			printf((user_param->cpu_util_data.enable ? RESULT_EXT_CPU_UTIL : RESULT_EXT));
		}
	}

	latency = median / cycles_rtt_quotient;
	stdev = sqrt(stdev_sum / measure_cnt);
	iters_99 = ceil((measure_cnt) * 0.99);
	iters_99_9 = ceil((measure_cnt) * 0.999);

	if(user_param->out_json) {
		int out_json_fd = open_file_write(user_param->out_json_file_name);
		if(out_json_fd >= 0){
			dprintf(out_json_fd,"{\n");
			write_test_info_to_file(out_json_fd, user_param);
			write_report_lat_to_file(out_json_fd, user_param, latency, stdev, average_sum, average, stdev_sum,
					iters_99, iters_99_9, cycles_rtt_quotient, delta, measure_cnt);
			dprintf(out_json_fd,"}\n");
			close(out_json_fd);
		}
	}

	if (user_param->output == OUTPUT_LAT)
		printf("%lf\n",average);
	else {
		printf(REPORT_FMT_LAT,
				(unsigned long)user_param->size,
				user_param->iters,
				delta[0] / cycles_rtt_quotient,
				delta[measure_cnt] / cycles_rtt_quotient,
				latency,
				average,
				stdev,
				delta[iters_99] / cycles_rtt_quotient,
				delta[iters_99_9] / cycles_rtt_quotient);
		printf( user_param->cpu_util_data.enable ? REPORT_EXT_CPU_UTIL : REPORT_EXT , calc_cpu_util(user_param));
	}

	if (user_param->counter_ctx) {
		counters_print(user_param->counter_ctx);
	}

	free(delta);
}

void write_report_lat_duration_to_file (int out_json_fd, struct perftest_parameters *user_param, double latency, double tps){

	dprintf(out_json_fd, "\"results\": {\n");

	if (user_param->output == OUTPUT_LAT) {
		dprintf(out_json_fd, "\"t_avg\": %lf\n",latency);
	}
	else {
		dprintf(out_json_fd, REPORT_FMT_LAT_DUR_JSON,
				user_param->size,
				user_param->iters,
				latency, tps);
		dprintf(out_json_fd,  user_param->cpu_util_data.enable ?
		REPORT_EXT_CPU_UTIL_JSON : REPORT_EXT_JSON,
		calc_cpu_util(user_param));
	}

	dprintf(out_json_fd, "}\n");
}
/******************************************************************************
 *
 ******************************************************************************/
static void calc_lat_duration(struct perftest_parameters *user_param, uint64_t iters,
		cycles_t sample_time, double *latency, double *tps)
{
	int rtt_factor;
	double cycles_to_units;

	rtt_factor = (user_param->verb == READ || user_param->verb == ATOMIC) ? 1 : 2;
	cycles_to_units = get_cpu_mhz(user_param->cpu_freq_f);

	*latency = (((sample_time / cycles_to_units) / rtt_factor) / iters);
	*tps = iters / (sample_time / (cycles_to_units * 1000000));
}

static void print_lat_duration_row(struct perftest_parameters *user_param, uint64_t iters,
		double latency, double tps)
{
	if (user_param->output == OUTPUT_LAT) {
		printf("%lf\n",latency);
	}
	else {
		printf(REPORT_FMT_LAT_DUR,
				user_param->size,
				iters,
				latency, tps);
		printf( user_param->cpu_util_data.enable ? REPORT_EXT_CPU_UTIL : REPORT_EXT , calc_cpu_util(user_param));
	}

	if (user_param->counter_ctx) {
		counters_print(user_param->counter_ctx);
	}
}

void print_report_lat_duration (struct perftest_parameters *user_param)
{
	double latency, tps;

	calc_lat_duration(user_param, user_param->iters,
			user_param->tcompleted[0] - user_param->tposted[0], &latency, &tps);

	if(user_param->out_json) {
		int out_json_fd = open_file_write(user_param->out_json_file_name);
		if(out_json_fd >= 0){
			dprintf(out_json_fd,"{\n");
			write_test_info_to_file(out_json_fd, user_param);
			write_report_lat_duration_to_file(out_json_fd, user_param, latency, tps);
			dprintf(out_json_fd,"}\n");
			close(out_json_fd);
		}
	}

	print_lat_duration_row(user_param, user_param->iters, latency, tps);
}

/******************************************************************************
 *
 ******************************************************************************/
void print_report_lat_interval (struct perftest_parameters *user_param,
		uint64_t interval_iters, cycles_t interval_time)
{
	double latency, tps;

	/* Nothing completed: the peer is not answering, and a row of zeroes
	 * would read as a measurement. */
	if (!interval_iters || !interval_time)
		return;

	calc_lat_duration(user_param, interval_iters, interval_time, &latency, &tps);
	print_lat_duration_row(user_param, interval_iters, latency, tps);
}

void print_report_fs_rate (struct perftest_parameters *user_param)
{

	double cycles_to_units, units_to_sec;
	cycles_t average_sum = 0;
	cycles_t *delta = NULL;
	const char* units;
	double latency = 0, average = 0, fps = 0;
	int measure_cnt = 1;

	if (user_param->r_flag->cycles) {
		cycles_to_units = 1;
		units = CYCLES;
		units_to_sec =  get_cpu_mhz(user_param->cpu_freq_f);
	} else {
		cycles_to_units = get_cpu_mhz(user_param->cpu_freq_f);
		units = USEC;
		units_to_sec = 1000000;
	}

	if (user_param->test_type == ITERATIONS) {
		int i;
		cycles_t median;
		measure_cnt = user_param->flows;
		ALLOCATE(delta, cycles_t, measure_cnt);

		for (i = 0; i < measure_cnt; ++i)
			delta[i] = user_param->tcompleted[i] - user_param->tposted[i];

		if (user_param->r_flag->unsorted) {
			printf("#, %s\n", units);
			for (i = 0; i < measure_cnt; ++i)
				printf("%d, %g\n", i + 1, delta[i] / cycles_to_units);
		}

		qsort(delta, measure_cnt, sizeof *delta, cycles_compare);
		median = get_median(measure_cnt, delta);

		/* calcualte average sum on sorted array*/
		for (i = 0; i < measure_cnt; ++i)
			average_sum += delta[i];


		average = average_sum / measure_cnt / cycles_to_units;


		if (user_param->r_flag->histogram) {
			printf("#, %s\n", units);
			for (i = 0; i < measure_cnt; ++i)
				printf("%d, %g\n", i + 1, delta[i] / cycles_to_units);
		}
		latency = median / cycles_to_units;
	}
	else {
		cycles_t test_sample_time = (user_param->tcompleted[0] - user_param->tposted[0]);
		latency = test_sample_time  / user_param->iters / cycles_to_units;
		average = latency;
		fps = user_param->iters / (test_sample_time / (cycles_to_units * units_to_sec));
	}

	if (user_param->output == FULL_VERBOSITY) {
		printf(RESULT_LINE);
		printf("%s", (user_param->test_type == ITERATIONS) ? RESULT_FMT_FS_RATE : RESULT_FMT_FS_RATE_DUR);
		printf((user_param->cpu_util_data.enable ? RESULT_EXT_CPU_UTIL : RESULT_EXT));
	}

	if (user_param->output == OUTPUT_LAT)
		printf("%lf\n", average);
	else {
		if (user_param->test_type == ITERATIONS) {
			fps = measure_cnt / (average_sum / (cycles_to_units * units_to_sec));
			printf(REPORT_FMT_FS_RATE,
				user_param->iters,
				delta[0] / cycles_to_units,
				delta[measure_cnt - 1] / cycles_to_units,
				latency,
				average,
				fps);
		} else {
			printf(REPORT_FMT_FS_RATE_DUR,
				user_param->iters,
				latency,
				fps);
		}
		printf(user_param->cpu_util_data.enable ? REPORT_EXT_CPU_UTIL : REPORT_EXT, calc_cpu_util(user_param));
	}

	free(delta);
}

/******************************************************************************
 * End
 ******************************************************************************/
