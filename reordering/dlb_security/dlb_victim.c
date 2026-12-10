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

#define REORDER_SN     64
#define CQ_DEPTH       32
#define HL_ENTRIES     64
#define STEADY_WINDOW  32
#define HEAVY_WINDOW   64

typedef enum {
    MODE_STEADY = 0,
    MODE_BURST,
    MODE_HEAVY_VAR
} victim_mode_t;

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
        fprintf(stderr, "Warning: failed to pin victim thread to CPU %d: %s\n",
                cpu, strerror(rc));
    }
}

/* Synthetic variable-duration CPU work (matches Tokio-style heavy-every-8th workload) */
static inline uint64_t synthetic_hash(uint64_t seed, int iters) {
    uint64_t h = seed ^ 0xcbf29ce484222325ULL;
    for (int i = 0; i < iters; i++) {
        h ^= (h >> 12);
        h ^= (h << 25);
        h ^= (h >> 27);
        h *= 0x2545F4914F6CDD1DULL;
    }
    return h;
}

typedef struct {
    dlb_port_hdl_t prod_port;
    dlb_port_hdl_t worker_port_a; /* Holds event 0 in burst mode; sole worker in other modes */
    dlb_port_hdl_t worker_port_b; /* Forwards events 1..63 in burst mode */
    dlb_port_hdl_t cons_port;
    int ldb_qid;
    int cons_qid;
    int base_cpu;
    victim_mode_t mode;
    double duration_sec;
    atomic_uint_fast64_t head_held_epoch;
    atomic_uint_fast64_t consumed;
    atomic_uint_fast64_t bursts_completed;
} victim_ctx_t;

static void *victim_producer(void *arg) {
    victim_ctx_t *ctx = (victim_ctx_t *)arg;
    pin_to_cpu(ctx->base_cpu);

    uint64_t end_ns = now_ns() + (uint64_t)(ctx->duration_sec * 1e9);
    uint64_t seq = 0;
    uint64_t epoch = 0;
    dlb_event_t ev;

    while (!g_stop && now_ns() < end_ns) {
        if (ctx->mode == MODE_BURST) {
            uint64_t epoch_start = seq;
            epoch++;

            /* 1. Enqueue event 0 alone so worker_port_a deterministically holds the head */
            memset(&ev, 0, sizeof(ev));
            ev.send.queue_id   = ctx->ldb_qid;
            ev.send.sched_type = SCHED_ORDERED;
            ev.send.priority   = 0;
            ev.send.udata64    = seq++;
            while (dlb_send(ctx->prod_port, 1, &ev) == 0 && !g_stop) {
                __builtin_ia32_pause();
            }

            /* 2. Wait until worker_port_a has captured event 0 and switched to worker_port_b */
            while (atomic_load_explicit(&ctx->head_held_epoch, memory_order_acquire) < epoch &&
                   !g_stop) {
                __builtin_ia32_pause();
            }
            if (g_stop) break;

            /* 3. Enqueue events 1..63 to fill the 64-slot hardware reorder buffer */
            for (int k = 1; k < REORDER_SN && !g_stop; k++) {
                memset(&ev, 0, sizeof(ev));
                ev.send.queue_id   = ctx->ldb_qid;
                ev.send.sched_type = SCHED_ORDERED;
                ev.send.priority   = 0;
                ev.send.udata64    = seq++;
                while (dlb_send(ctx->prod_port, 1, &ev) == 0 && !g_stop) {
                    __builtin_ia32_pause();
                }
            }

            /* 4. Wait for the full 64-event retirement burst to drain at consumer */
            while (atomic_load_explicit(&ctx->consumed, memory_order_acquire) <
                   epoch_start + REORDER_SN && !g_stop) {
                __builtin_ia32_pause();
            }
            atomic_fetch_add(&ctx->bursts_completed, 1);
        } else {
            uint64_t win = (ctx->mode == MODE_STEADY) ? STEADY_WINDOW : HEAVY_WINDOW;
            while ((seq - atomic_load_explicit(&ctx->consumed, memory_order_acquire)) >= win &&
                   !g_stop) {
                if (now_ns() >= end_ns) {
                    g_stop = 1;
                    break;
                }
                __builtin_ia32_pause();
            }
            if (g_stop) break;

            memset(&ev, 0, sizeof(ev));
            ev.send.queue_id   = ctx->ldb_qid;
            ev.send.sched_type = SCHED_ORDERED;
            ev.send.priority   = 0;
            ev.send.udata64    = seq++;

            while (dlb_send(ctx->prod_port, 1, &ev) == 0 && !g_stop) {
                __builtin_ia32_pause();
            }
        }
    }

    g_stop = 1;
    return NULL;
}

static void *victim_worker(void *arg) {
    victim_ctx_t *ctx = (victim_ctx_t *)arg;
    pin_to_cpu(ctx->base_cpu + 1);

    dlb_event_t ev;
    volatile uint64_t sink = 0;
    uint64_t epoch = 0;

    if (ctx->mode == MODE_BURST) {
        /* Start with only port A enabled so it receives event 0 */
        dlb_disable_port(ctx->worker_port_b);
    }

    while (!g_stop) {
        if (ctx->mode == MODE_BURST) {
            /* 1. Receive and HOLD event 0 on worker_port_a */
            dlb_event_t held_ev;
            int got_head = 0;
            while (!got_head && !g_stop) {
                int n = dlb_recv(ctx->worker_port_a, 1, false, &held_ev);
                if (n > 0) got_head = 1;
            }
            if (g_stop) break;
            uint64_t head_payload = held_ev.recv.udata64;

            /* 2. Disable port A, enable port B, and tell producer to send events 1..63 */
            dlb_disable_port(ctx->worker_port_a);
            dlb_enable_port(ctx->worker_port_b);
            epoch++;
            atomic_store_explicit(&ctx->head_held_epoch, epoch, memory_order_release);

            /* 3. Receive and forward events 1..63 on worker_port_b (buffers in 64-slot ROB) */
            int forwarded = 0;
            while (forwarded < REORDER_SN - 1 && !g_stop) {
                int n = dlb_recv(ctx->worker_port_b, 1, false, &ev);
                if (n <= 0) continue;

                uint64_t p = ev.recv.udata64;
                memset(&ev, 0, sizeof(ev));
                ev.send.queue_id   = ctx->cons_qid;
                ev.send.sched_type = SCHED_DIRECTED;
                ev.send.udata64    = p;
                while (dlb_forward(ctx->worker_port_b, 1, &ev) == 0 && !g_stop) {
                    __builtin_ia32_pause();
                }
                forwarded++;
            }
            if (g_stop) break;

            /* 4. Re-enable port A (queue is empty) and forward event 0 -> 64-event burst! */
            dlb_disable_port(ctx->worker_port_b);
            dlb_enable_port(ctx->worker_port_a);

            memset(&held_ev, 0, sizeof(held_ev));
            held_ev.send.queue_id   = ctx->cons_qid;
            held_ev.send.sched_type = SCHED_DIRECTED;
            held_ev.send.udata64    = head_payload;
            while (dlb_forward(ctx->worker_port_a, 1, &held_ev) == 0 && !g_stop) {
                __builtin_ia32_pause();
            }
        } else {
            int n = dlb_recv(ctx->worker_port_a, 1, false, &ev);
            if (n <= 0) continue;

            uint64_t seq = ev.recv.udata64;
            if (ctx->mode == MODE_STEADY) {
                sink ^= synthetic_hash(seq, 4);
            } else {
                /* heavy_var: heavy hash on every 8th event to mimic Tokio HOL stalls */
                int iters = ((seq % 8) == 0) ? 4000 : 16;
                sink ^= synthetic_hash(seq, iters);
            }

            memset(&ev, 0, sizeof(ev));
            ev.send.queue_id   = ctx->cons_qid;
            ev.send.sched_type = SCHED_DIRECTED;
            ev.send.udata64    = seq;
            while (dlb_forward(ctx->worker_port_a, 1, &ev) == 0 && !g_stop) {
                __builtin_ia32_pause();
            }
        }
    }
    (void)sink;
    return NULL;
}

static void *victim_consumer(void *arg) {
    victim_ctx_t *ctx = (victim_ctx_t *)arg;
    pin_to_cpu(ctx->base_cpu + 2);

    dlb_event_t evs[16];
    uint64_t total = 0;

    while (!g_stop) {
        int n = dlb_recv(ctx->cons_port, 16, false, evs);
        if (n > 0) {
            total += (uint64_t)n;
            atomic_store_explicit(&ctx->consumed, total, memory_order_release);
        }
    }
    return NULL;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [-d dev_id] [-c base_cpu] [-m mode] [-t duration_sec]\n"
            "  -d <dev_id>       DLB device ID (0 or 1, default: 0)\n"
            "  -c <base_cpu>     Base CPU for pinning prod/worker/cons (default: 4)\n"
            "  -m <mode>         steady | burst | heavy_var (default: burst)\n"
            "  -t <duration_sec> Run duration in seconds (default: 10)\n",
            prog);
}

int main(int argc, char **argv) {
    int dev_id = 0;
    int base_cpu = 4;
    victim_mode_t mode = MODE_BURST;
    const char *mode_str = "burst";
    double duration_sec = 10.0;

    int opt;
    while ((opt = getopt(argc, argv, "d:c:m:t:h")) != -1) {
        switch (opt) {
            case 'd': dev_id = atoi(optarg); break;
            case 'c': base_cpu = atoi(optarg); break;
            case 'm':
                mode_str = optarg;
                if (strcmp(optarg, "steady") == 0) mode = MODE_STEADY;
                else if (strcmp(optarg, "burst") == 0) mode = MODE_BURST;
                else if (strcmp(optarg, "heavy_var") == 0) mode = MODE_HEAVY_VAR;
                else {
                    fprintf(stderr, "Unknown mode: %s\n", optarg);
                    return 1;
                }
                break;
            case 't': duration_sec = atof(optarg); break;
            default: usage(argv[0]); return 1;
        }
    }

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    dlb_hdl_t dlb = NULL;
    if (dlb_open(dev_id, &dlb) != 0) {
        fprintf(stderr, "Victim dlb_open(%d) failed: %s\n", dev_id, strerror(errno));
        return 1;
    }
    int exit_code = 1;

    dlb_dev_cap_t cap;
    dlb_resources_t rsrcs;
    if (dlb_get_dev_capabilities(dlb, &cap) != 0 ||
        dlb_get_num_resources(dlb, &rsrcs) != 0) {
        fprintf(stderr, "Victim failed to query DLB%d resources\n", dev_id);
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
        fprintf(stderr, "Victim: no available SN slots on /dev/dlb%d\n", dev_id);
        dlb_close(dlb);
        return 1;
    }

    int num_ldb_ports = (mode == MODE_BURST) ? 2 : 1;

    dlb_create_sched_domain_t dom_args;
    memset(&dom_args, 0, sizeof(dom_args));
    dom_args.num_ldb_queues              = 1;
    dom_args.num_ldb_ports               = num_ldb_ports;
    dom_args.num_dir_ports               = 2;
    dom_args.num_ldb_event_state_entries = num_ldb_ports * HL_ENTRIES;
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
        fprintf(stderr, "Victim dlb_create_sched_domain failed: %s\n", strerror(errno));
        dlb_close(dlb);
        return 1;
    }

    dlb_domain_hdl_t domain = dlb_attach_sched_domain(dlb, domain_id);
    if (!domain) {
        dlb_reset_sched_domain(dlb, domain_id);
        dlb_close(dlb);
        return 1;
    }

    dlb_port_hdl_t prod_port     = NULL;
    dlb_port_hdl_t worker_port_a = NULL;
    dlb_port_hdl_t worker_port_b = NULL;
    dlb_port_hdl_t cons_port     = NULL;

    /* Create credit pool(s) before creating ports */
    int ldb_pool_id = -1;
    int dir_pool_id = -1;
    int comb_pool_id = -1;
    if (cap.combined_credits) {
        comb_pool_id = dlb_create_credit_pool(domain, 512);
        if (comb_pool_id < 0) {
            fprintf(stderr, "Victim dlb_create_credit_pool failed: %s\n", strerror(errno));
            goto err_dom;
        }
    } else {
        ldb_pool_id = dlb_create_ldb_credit_pool(domain, 256);
        dir_pool_id = dlb_create_dir_credit_pool(domain, 256);
        if (ldb_pool_id < 0 || dir_pool_id < 0) {
            fprintf(stderr, "Victim failed to create LDB/DIR credit pools: %s\n", strerror(errno));
            goto err_dom;
        }
    }

    dlb_create_ldb_queue_t ldb_q_args;
    memset(&ldb_q_args, 0, sizeof(ldb_q_args));
    ldb_q_args.num_sequence_numbers = REORDER_SN;
    int ldb_qid = dlb_create_ldb_queue(domain, &ldb_q_args);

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

    int worker_pid_a = dlb_create_ldb_port(domain, &ldb_p_args);
    int worker_pid_b = (mode == MODE_BURST) ? dlb_create_ldb_port(domain, &ldb_p_args) : -1;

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

    if (ldb_qid < 0 || worker_pid_a < 0 || (mode == MODE_BURST && worker_pid_b < 0) ||
        prod_qid < 0 || prod_pid < 0 || cons_qid < 0 || cons_pid < 0) {
        fprintf(stderr, "Victim failed to create queues/ports: %s\n", strerror(errno));
        goto err_dom;
    }

    prod_port     = dlb_attach_dir_port(domain, prod_pid);
    worker_port_a = dlb_attach_ldb_port(domain, worker_pid_a);
    if (mode == MODE_BURST) {
        worker_port_b = dlb_attach_ldb_port(domain, worker_pid_b);
    }
    cons_port     = dlb_attach_dir_port(domain, cons_pid);
    if (!prod_port || !worker_port_a || (mode == MODE_BURST && !worker_port_b) || !cons_port) {
        fprintf(stderr, "Victim failed to attach ports: %s\n", strerror(errno));
        goto err_ports;
    }

    if (dlb_link_queue(worker_port_a, ldb_qid, 0) != 0) goto err_ports;
    if (mode == MODE_BURST && dlb_link_queue(worker_port_b, ldb_qid, 0) != 0) goto err_ports;

    dlb_launch_domain_alert_thread(domain, NULL, NULL);
    if (dlb_start_sched_domain(domain) != 0) goto err_ports;

    victim_ctx_t ctx = {
        .prod_port        = prod_port,
        .worker_port_a    = worker_port_a,
        .worker_port_b    = worker_port_b,
        .cons_port        = cons_port,
        .ldb_qid          = ldb_qid,
        .cons_qid         = cons_qid,
        .base_cpu         = base_cpu,
        .mode             = mode,
        .duration_sec     = duration_sec,
        .head_held_epoch  = 0,
        .consumed         = 0,
        .bursts_completed = 0,
    };

    pthread_t t_cons, t_work, t_prod;
    pthread_create(&t_cons, NULL, victim_consumer, &ctx);
    pthread_create(&t_work, NULL, victim_worker, &ctx);
    pthread_create(&t_prod, NULL, victim_producer, &ctx);

    pthread_join(t_prod, NULL);
    pthread_join(t_work, NULL);
    pthread_join(t_cons, NULL);

    printf("VICTIM dev=/dev/dlb%d cpus=%d-%d mode=%s consumed=%" PRIu64 " bursts=%" PRIu64 "\n",
           dev_id, base_cpu, base_cpu + 2, mode_str,
           atomic_load(&ctx.consumed), atomic_load(&ctx.bursts_completed));

    exit_code = 0;

err_ports:
    if (prod_port) dlb_detach_port(prod_port);
    if (worker_port_a) dlb_detach_port(worker_port_a);
    if (worker_port_b) dlb_detach_port(worker_port_b);
    if (cons_port) dlb_detach_port(cons_port);
err_dom:
    dlb_detach_sched_domain(domain);
    dlb_reset_sched_domain(dlb, domain_id);
    dlb_close(dlb);
    return exit_code;
}