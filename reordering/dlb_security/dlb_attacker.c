#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dlb.h"

#define WARMUP_EVENTS  1000
#define REORDER_SN     64
#define CQ_DEPTH       32
#define HL_ENTRIES     64

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void pin_to_cpu(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    if (rc != 0) {
        fprintf(stderr, "Warning: failed to pin thread to CPU %d: %s\n",
                cpu, strerror(rc));
    }
}

typedef struct {
    dlb_port_hdl_t prod_port;
    dlb_port_hdl_t worker_port;
    dlb_port_hdl_t cons_port;
    int ldb_qid;
    int cons_qid;
    int base_cpu;
    uint64_t total_events;
    uint64_t warmup_events;
    uint64_t *send_ts;
    uint64_t *latencies_ns;
    atomic_uint_fast64_t completed;
    atomic_int order_errors;
} attacker_ctx_t;

static void *producer_thread(void *arg) {
    attacker_ctx_t *ctx = (attacker_ctx_t *)arg;
    pin_to_cpu(ctx->base_cpu);

    dlb_event_t ev;
    for (uint64_t seq = 0; seq < ctx->total_events && !g_stop; seq++) {
        memset(&ev, 0, sizeof(ev));
        ev.send.queue_id   = ctx->ldb_qid;
        ev.send.sched_type = SCHED_ORDERED;
        ev.send.priority   = 0;
        ev.send.flow_id    = 0;
        ev.send.udata64    = seq;

        ctx->send_ts[seq] = now_ns();

        int ret;
        do {
            ret = dlb_send(ctx->prod_port, 1, &ev);
        } while (ret == 0 && !g_stop);

        if (ret < 0) {
            fprintf(stderr, "Attacker producer dlb_send error: %s\n", strerror(errno));
            g_stop = 1;
            break;
        }

        /* Keep 1 event in flight for clean hardware latency probing */
        while (atomic_load_explicit(&ctx->completed, memory_order_acquire) <= seq && !g_stop) {
            __builtin_ia32_pause();
        }
    }
    return NULL;
}

static void *worker_thread(void *arg) {
    attacker_ctx_t *ctx = (attacker_ctx_t *)arg;
    pin_to_cpu(ctx->base_cpu + 1);

    dlb_event_t ev;
    uint64_t processed = 0;

    while (processed < ctx->total_events && !g_stop) {
        int n = dlb_recv(ctx->worker_port, 1, false, &ev);
        if (n < 0) {
            if (errno == EAGAIN) continue;
            fprintf(stderr, "Attacker worker dlb_recv error: %s\n", strerror(errno));
            g_stop = 1;
            break;
        }
        if (n == 0) continue;

        uint64_t payload = ev.recv.udata64;
        memset(&ev, 0, sizeof(ev));
        ev.send.queue_id   = ctx->cons_qid;
        ev.send.sched_type = SCHED_DIRECTED;
        ev.send.priority   = 0;
        ev.send.udata64    = payload;

        int ret;
        do {
            ret = dlb_forward(ctx->worker_port, 1, &ev);
        } while (ret == 0 && !g_stop);

        if (ret < 0) {
            fprintf(stderr, "Attacker worker dlb_forward error: %s\n", strerror(errno));
            g_stop = 1;
            break;
        }
        processed++;
    }
    return NULL;
}

static void *consumer_thread(void *arg) {
    attacker_ctx_t *ctx = (attacker_ctx_t *)arg;
    pin_to_cpu(ctx->base_cpu + 2);

    dlb_event_t ev;
    uint64_t expected = 0;

    while (expected < ctx->total_events && !g_stop) {
        int n = dlb_recv(ctx->cons_port, 1, false, &ev);
        if (n < 0) {
            if (errno == EAGAIN) continue;
            fprintf(stderr, "Attacker consumer dlb_recv error: %s\n", strerror(errno));
            g_stop = 1;
            break;
        }
        if (n == 0) continue;

        uint64_t t1 = now_ns();
        uint64_t seq = ev.recv.udata64;

        if (seq != expected) {
            atomic_fetch_add(&ctx->order_errors, 1);
        }

        if (expected >= ctx->warmup_events) {
            ctx->latencies_ns[expected - ctx->warmup_events] = t1 - ctx->send_ts[expected];
        }

        expected++;
        atomic_store_explicit(&ctx->completed, expected, memory_order_release);
    }
    return NULL;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static uint64_t percentile_sorted(const uint64_t *arr, size_t n, double p) {
    if (n == 0) return 0;
    size_t idx = (size_t)(p * (double)(n - 1));
    if (idx >= n) idx = n - 1;
    return arr[idx];
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [-d dev_id] [-c base_cpu] [-n samples] [-o output.csv]\n"
            "  -d <dev_id>     DLB device ID (0 or 1, default: 0)\n"
            "  -c <base_cpu>   Base CPU for pinning prod/worker/cons (default: 0)\n"
            "  -n <samples>    Number of measured samples (default: 50000)\n"
            "  -o <output.csv> Output CSV path (default: attacker_lat.csv)\n",
            prog);
}

int main(int argc, char **argv) {
    int dev_id = 0;
    int base_cpu = 0;
    uint64_t samples = 50000;
    const char *out_path = "attacker_lat.csv";

    int opt;
    while ((opt = getopt(argc, argv, "d:c:n:o:h")) != -1) {
        switch (opt) {
            case 'd': dev_id = atoi(optarg); break;
            case 'c': base_cpu = atoi(optarg); break;
            case 'n': samples = strtoull(optarg, NULL, 10); break;
            case 'o': out_path = optarg; break;
            default: usage(argv[0]); return 1;
        }
    }

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    dlb_hdl_t dlb = NULL;
    if (dlb_open(dev_id, &dlb) != 0) {
        fprintf(stderr, "dlb_open(%d) failed: %s\n", dev_id, strerror(errno));
        return 1;
    }
    int exit_code = 1;

    dlb_dev_cap_t cap;
    dlb_resources_t rsrcs;
    if (dlb_get_dev_capabilities(dlb, &cap) != 0 ||
        dlb_get_num_resources(dlb, &rsrcs) != 0) {
        fprintf(stderr, "Failed to query DLB%d capabilities/resources\n", dev_id);
        dlb_close(dlb);
        return 1;
    }

    int sn_group = -1;
    for (int g = 0; g < 2; g++) {
        if (rsrcs.num_sn_slots[g] > 0) {
            sn_group = g;
            break;
        }
    }
    if (sn_group < 0) {
        fprintf(stderr, "No available ordered sequence number slots on /dev/dlb%d\n", dev_id);
        dlb_close(dlb);
        return 1;
    }

    dlb_create_sched_domain_t dom_args;
    memset(&dom_args, 0, sizeof(dom_args));
    dom_args.num_ldb_queues              = 1;
    dom_args.num_ldb_ports               = 1;
    dom_args.num_dir_ports               = 2; /* 1 producer + 1 consumer */
    dom_args.num_ldb_event_state_entries = HL_ENTRIES;
    dom_args.num_sn_slots[sn_group]      = 1;
    if (cap.combined_credits) {
        dom_args.num_credits      = 512;
        dom_args.num_credit_pools = 1;
    } else {
        dom_args.num_ldb_credits      = 256;
        dom_args.num_dir_credits      = 256;
        dom_args.num_ldb_credit_pools = 1;
        dom_args.num_dir_credit_pools = 1;
    }

    int domain_id = dlb_create_sched_domain(dlb, &dom_args);
    if (domain_id < 0) {
        fprintf(stderr, "dlb_create_sched_domain failed on /dev/dlb%d: %s\n",
                dev_id, strerror(errno));
        dlb_close(dlb);
        return 1;
    }

    dlb_domain_hdl_t domain = dlb_attach_sched_domain(dlb, domain_id);
    if (!domain) {
        fprintf(stderr, "dlb_attach_sched_domain failed: %s\n", strerror(errno));
        dlb_reset_sched_domain(dlb, domain_id);
        dlb_close(dlb);
        return 1;
    }

    dlb_port_hdl_t prod_port   = NULL;
    dlb_port_hdl_t worker_port = NULL;
    dlb_port_hdl_t cons_port   = NULL;

    /* Create credit pool(s) before creating ports */
    int ldb_pool_id = -1;
    int dir_pool_id = -1;
    int comb_pool_id = -1;
    if (cap.combined_credits) {
        comb_pool_id = dlb_create_credit_pool(domain, 512);
        if (comb_pool_id < 0) {
            fprintf(stderr, "dlb_create_credit_pool failed: %s\n", strerror(errno));
            goto err_dom;
        }
    } else {
        ldb_pool_id = dlb_create_ldb_credit_pool(domain, 256);
        dir_pool_id = dlb_create_dir_credit_pool(domain, 256);
        if (ldb_pool_id < 0 || dir_pool_id < 0) {
            fprintf(stderr, "Failed to create LDB/DIR credit pools: %s\n", strerror(errno));
            goto err_dom;
        }
    }

    /* Create 1 ordered LDB queue (64 sequence numbers) */
    dlb_create_ldb_queue_t ldb_q_args;
    memset(&ldb_q_args, 0, sizeof(ldb_q_args));
    ldb_q_args.num_sequence_numbers = REORDER_SN;
    int ldb_qid = dlb_create_ldb_queue(domain, &ldb_q_args);
    if (ldb_qid < 0) {
        fprintf(stderr, "dlb_create_ldb_queue failed: %s\n", strerror(errno));
        goto err_dom;
    }

    /* Create 1 LDB worker port */
    dlb_create_port_t ldb_p_args;
    memset(&ldb_p_args, 0, sizeof(ldb_p_args));
    if (cap.combined_credits) {
        ldb_p_args.credit_pool_id = comb_pool_id;
    } else {
        ldb_p_args.ldb_credit_pool_id = ldb_pool_id;
        ldb_p_args.dir_credit_pool_id = dir_pool_id;
    }
    ldb_p_args.cq_depth                    = CQ_DEPTH;
    ldb_p_args.num_ldb_event_state_entries = HL_ENTRIES;
    ldb_p_args.cos_id                      = DLB_PORT_COS_ID_ANY;
    int worker_pid = dlb_create_ldb_port(domain, &ldb_p_args);
    if (worker_pid < 0) {
        fprintf(stderr, "dlb_create_ldb_port failed: %s\n", strerror(errno));
        goto err_dom;
    }

    /* Create DIR producer port and DIR consumer queue/port */
    dlb_create_port_t dir_p_args;
    memset(&dir_p_args, 0, sizeof(dir_p_args));
    if (cap.combined_credits) {
        dir_p_args.credit_pool_id = comb_pool_id;
    } else {
        dir_p_args.ldb_credit_pool_id = ldb_pool_id;
        dir_p_args.dir_credit_pool_id = dir_pool_id;
    }
    dir_p_args.cq_depth = CQ_DEPTH;

    int prod_qid = dlb_create_dir_queue(domain, -1);
    int prod_pid = dlb_create_dir_port(domain, &dir_p_args, prod_qid);
    int cons_qid = dlb_create_dir_queue(domain, -1);
    int cons_pid = dlb_create_dir_port(domain, &dir_p_args, cons_qid);
    if (prod_qid < 0 || prod_pid < 0 || cons_qid < 0 || cons_pid < 0) {
        fprintf(stderr, "Failed to create DIR queues/ports: %s\n", strerror(errno));
        goto err_dom;
    }

    prod_port   = dlb_attach_dir_port(domain, prod_pid);
    worker_port = dlb_attach_ldb_port(domain, worker_pid);
    cons_port   = dlb_attach_dir_port(domain, cons_pid);
    if (!prod_port || !worker_port || !cons_port) {
        fprintf(stderr, "Failed to attach ports: %s\n", strerror(errno));
        goto err_ports;
    }

    if (dlb_link_queue(worker_port, ldb_qid, 0) != 0) {
        fprintf(stderr, "dlb_link_queue failed: %s\n", strerror(errno));
        goto err_ports;
    }

    if (dlb_launch_domain_alert_thread(domain, NULL, NULL) != 0) {
        fprintf(stderr, "Warning: dlb_launch_domain_alert_thread failed\n");
    }

    if (dlb_start_sched_domain(domain) != 0) {
        fprintf(stderr, "dlb_start_sched_domain failed: %s\n", strerror(errno));
        goto err_ports;
    }

    uint64_t total = samples + WARMUP_EVENTS;
    uint64_t *send_ts      = calloc(total, sizeof(uint64_t));
    uint64_t *latencies_ns = calloc(samples, sizeof(uint64_t));
    if (!send_ts || !latencies_ns) {
        fprintf(stderr, "Out of memory\n");
        free(send_ts);
        free(latencies_ns);
        goto err_ports;
    }

    attacker_ctx_t ctx = {
        .prod_port     = prod_port,
        .worker_port   = worker_port,
        .cons_port     = cons_port,
        .ldb_qid       = ldb_qid,
        .cons_qid      = cons_qid,
        .base_cpu      = base_cpu,
        .total_events  = total,
        .warmup_events = WARMUP_EVENTS,
        .send_ts       = send_ts,
        .latencies_ns  = latencies_ns,
        .completed     = 0,
        .order_errors  = 0,
    };

    pthread_t t_cons, t_work, t_prod;
    pthread_create(&t_cons, NULL, consumer_thread, &ctx);
    pthread_create(&t_work, NULL, worker_thread, &ctx);
    pthread_create(&t_prod, NULL, producer_thread, &ctx);

    pthread_join(t_prod, NULL);
    pthread_join(t_work, NULL);
    pthread_join(t_cons, NULL);

    uint64_t recorded = 0;
    uint64_t done = atomic_load(&ctx.completed);
    if (done > WARMUP_EVENTS) {
        recorded = done - WARMUP_EVENTS;
        if (recorded > samples) recorded = samples;
    }

    FILE *fp = fopen(out_path, "w");
    if (!fp) {
        fprintf(stderr, "Failed to open %s: %s\n", out_path, strerror(errno));
        free(send_ts);
        free(latencies_ns);
        goto err_ports;
    }
    fprintf(fp, "sample_idx,latency_ns\n");
    for (uint64_t i = 0; i < recorded; i++) {
        fprintf(fp, "%" PRIu64 ",%" PRIu64 "\n", i, latencies_ns[i]);
    }
    fclose(fp);

    double sum = 0.0;
    for (uint64_t i = 0; i < recorded; i++) sum += (double)latencies_ns[i];
    double mean = recorded ? (sum / (double)recorded) : 0.0;

    qsort(latencies_ns, recorded, sizeof(uint64_t), cmp_u64);
    uint64_t p50 = percentile_sorted(latencies_ns, recorded, 0.50);
    uint64_t p95 = percentile_sorted(latencies_ns, recorded, 0.95);
    uint64_t p99 = percentile_sorted(latencies_ns, recorded, 0.99);

    printf("ATTACKER dev=/dev/dlb%d cpus=%d-%d samples=%" PRIu64 " order_errors=%d "
           "median_ns=%" PRIu64 " mean_ns=%.1f p95_ns=%" PRIu64 " p99_ns=%" PRIu64 "\n",
           dev_id, base_cpu, base_cpu + 2, recorded, atomic_load(&ctx.order_errors),
           p50, mean, p95, p99);

    free(send_ts);
    free(latencies_ns);
    exit_code = 0;

err_ports:
    if (prod_port) dlb_detach_port(prod_port);
    if (worker_port) dlb_detach_port(worker_port);
    if (cons_port) dlb_detach_port(cons_port);
err_dom:
    dlb_detach_sched_domain(domain);
    dlb_reset_sched_domain(dlb, domain_id);
    dlb_close(dlb);
    return exit_code;
}