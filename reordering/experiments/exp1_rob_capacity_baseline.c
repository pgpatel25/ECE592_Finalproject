/* SPDX-License-Identifier: BSD-3-Clause */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

#include "dlb.h"

#include <stdlib.h>
#include <time.h>

enum { PRODUCER, WORKER_1, WORKER_2, CONSUMER, PORT_COUNT };
enum { DIR_CREDITS = 128, MAX_EVENTS = 2048, EXTRA_CREDITS = 256 };
enum { STALL_MS = 100, RECOVERY_MS = 2000, QUIET_MS = 20 };

struct trial {
    unsigned count, attempts, sent, received, forwarded, delivered;
    unsigned later, before;
    unsigned char seen[MAX_EVENTS];
    int ordered;
    int valid;
};

static uint64_t micros(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

/* Drain the sink while waiting so its completion queue cannot block workers. */
static int drain(dlb_port_hdl_t sink, struct trial *t)
{
    for (unsigned i = 0; i <= t->count; ++i) {
        dlb_event_t e;
        int rc = dlb_recv(sink, 1, false, &e);
        if (rc <= 0)
            return rc;
        uint64_t id = e.recv.udata64;
        if (e.recv.error || id >= t->count || t->seen[id] ||
            (t->ordered && id != t->delivered))
            t->valid = 0;
        if (id < t->count)
            t->seen[id] = 1;
        ++t->delivered;
        if (dlb_release(sink, 1) != 1)
            return -1;
        if (!t->valid)
            return -1;
    }
    return -1;
}

enum operation { SUBMIT, RECEIVE, FORWARD };

static int transfer(enum operation op, dlb_port_hdl_t port,
                    dlb_port_hdl_t sink, dlb_event_t *e, struct trial *t,
                    unsigned timeout_ms)
{
    uint64_t deadline = micros() + timeout_ms * 1000;
    do {
        if (drain(sink, t) < 0)
            return -1;
        int rc;
        switch (op) {
        case SUBMIT:
            ++t->attempts;
            rc = dlb_send(port, 1, e);
            t->sent += rc == 1;
            break;
        case RECEIVE:
            rc = dlb_recv(port, 1, false, e);
            t->received += rc == 1;
            break;
        default:
            rc = dlb_forward(port, 1, e);
            t->forwarded += rc == 1;
            break;
        }
        if (rc != 0)
            return rc;
        usleep(50);
    } while (micros() < deadline);
    return 0;
}

static dlb_event_t result_event(int queue, unsigned id)
{
    dlb_event_t e = {0};
    e.send.queue_id = queue;
    e.send.sched_type = SCHED_ATOMIC;
    e.send.flow_id = 1;
    e.send.udata64 = id;
    return e;
}

static int run_trial(FILE *csv, dlb_hdl_t device, unsigned group, unsigned sn,
                     unsigned count, unsigned trial_id, unsigned credits,
                     unsigned cq, int ordered, int delay)
{
    dlb_domain_hdl_t domain = NULL;
    dlb_port_hdl_t ports[PORT_COUNT] = {0};
    dlb_create_sched_domain_t config = {
        .num_ldb_queues = 2,
        .num_ldb_ports = PORT_COUNT,
        .num_ldb_event_state_entries = 2 * cq * PORT_COUNT,
        .num_ldb_credits = credits,
        .num_dir_credits = DIR_CREDITS,
        .num_ldb_credit_pools = 1,
        .num_dir_credit_pools = 1,
    };
    dlb_create_ldb_queue_t queue = {
        .num_sequence_numbers = ordered ? sn : 0,
    };
    dlb_create_port_t port = {
        .cq_depth = cq,
        .num_ldb_event_state_entries = 2 * cq,
        .cos_id = DLB_PORT_COS_ID_ANY,
    };
    struct trial t = {.count = count, .ordered = ordered, .valid = 1};
    const char *stall = "none";
    const char *phase = "setup";
    int domain_id = -1, status = 1, held = 0;
    uint64_t recovery_start = 0, recovery_us = 0;

#define CHECK(call) do { if ((call) < 0) { perror(#call); goto cleanup; } } while (0)

    /* Use existing group configuration and link all ports before starting. */
    config.num_sn_slots[group] = ordered;
    CHECK(domain_id = dlb_create_sched_domain(device, &config));
    domain = dlb_attach_sched_domain(device, domain_id);
    if (!domain) {
        perror("dlb_attach_sched_domain");
        goto cleanup;
    }

    /* Use an ordered input queue and one result queue with a single consumer. */
    int ldb_pool, dir_pool, input_queue, result_queue;
    CHECK(ldb_pool = dlb_create_ldb_credit_pool(domain, credits));
    CHECK(dir_pool = dlb_create_dir_credit_pool(domain, DIR_CREDITS));
    port.ldb_credit_pool_id = ldb_pool;
    port.dir_credit_pool_id = dir_pool;
    CHECK(input_queue = dlb_create_ldb_queue(domain, &queue));
    queue.num_sequence_numbers = 0;
    CHECK(result_queue = dlb_create_ldb_queue(domain, &queue));

    for (int i = 0; i < PORT_COUNT; ++i) {
        int port_id;
        CHECK(port_id = dlb_create_ldb_port(domain, &port));
        ports[i] = dlb_attach_ldb_port(domain, port_id);
        if (!ports[i]) {
            perror("dlb_attach_ldb_port");
            goto cleanup;
        }
    }
    CHECK(dlb_link_queue(ports[WORKER_1], input_queue, 0));
    CHECK(dlb_link_queue(ports[WORKER_2], input_queue, 0));
    CHECK(dlb_link_queue(ports[CONSUMER], result_queue, 0));

    CHECK(dlb_launch_domain_alert_thread(domain, NULL, NULL));
    CHECK(dlb_start_sched_domain(domain));

    CHECK(dlb_disable_port_sched(ports[WORKER_2]));

    /* Keep at most one later event between submission and forwarding.
     * Worker 1 owns event 0. Worker 2 handles the rest on its own port.
     */
    dlb_port_hdl_t sink = ports[CONSUMER];
    const char *operations[] = {"submit", "worker_receive", "forward"};
    for (unsigned id = 0; id <= count; ++id) {
        dlb_port_hdl_t worker = ports[id ? WORKER_2 : WORKER_1];
        dlb_port_hdl_t endpoints[] = {ports[PRODUCER], worker, worker};
        dlb_event_t input = {0}, received, output = result_event(result_queue, id);
        input.send.queue_id = input_queue;
        input.send.sched_type = ordered ? SCHED_ORDERED : SCHED_UNORDERED;
        input.send.udata64 = id;
        dlb_event_t *events[] = {&input, &received, &output};

        for (enum operation op = SUBMIT; op <= FORWARD; ++op) {
            if (op == FORWARD && id == 0 && delay) {
                held = 1;
                break;
            }

            int rc = 0;
            if (id < count) {
                phase = operations[op];
                rc = transfer(op, endpoints[op], sink, events[op], &t,
                              held ? STALL_MS : RECOVERY_MS);
                if (rc == 0 && held)
                    stall = phase;
            }

            /* Release the head on the first stall or at the end of the sweep.
             * A stalled operation is retried without resubmitting the event.
             */
            if (held && rc == 0) {
                phase = "release_head";
                if (drain(sink, &t) < 0)
                    goto cleanup;
                t.before = t.delivered;
                if (ordered && t.before)
                    goto cleanup;
                dlb_event_t head = result_event(result_queue, 0);
                if (transfer(FORWARD, ports[WORKER_1], sink, &head, &t, RECOVERY_MS) != 1)
                    goto cleanup;
                recovery_start = micros();
                held = 0;
                if (id < count) {
                    phase = operations[op];
                    rc = transfer(op, endpoints[op], sink, events[op], &t, RECOVERY_MS);
                }
            }
            if (id == count)
                break;
            if (rc != 1)
                goto cleanup;
            if (op == RECEIVE && (received.recv.error || received.recv.udata64 != id))
                goto cleanup;
            if (op == FORWARD && held)
                ++t.later;
        }

        if (id == 0) {
            CHECK(dlb_disable_port_sched(ports[WORKER_1]));
            CHECK(dlb_enable_port_sched(ports[WORKER_2]));
        }
    }

    phase = "sink_drain";
    uint64_t deadline = micros() + RECOVERY_MS * 1000;
    while (t.delivered < count) {
        if (drain(sink, &t) < 0 || micros() >= deadline)
            goto cleanup;
        if (t.delivered < count)
            usleep(50);
    }
    if (recovery_start)
        recovery_us = micros() - recovery_start;

    phase = "extra_events";
    deadline = micros() + QUIET_MS * 1000;
    do {
        if (drain(sink, &t) < 0)
            goto cleanup;
        usleep(50);
    } while (micros() < deadline);

    status = !(t.sent == count && t.received == count && t.forwarded == count &&
               t.delivered == count && t.valid);
    phase = status ? "validation" : "complete";

cleanup:
    /* Detach handles before resetting the domain and closing the device. */
    for (int i = PORT_COUNT - 1; i >= 0; --i) {
        if (ports[i] && dlb_detach_port(ports[i]) < 0) {
            perror("dlb_detach_port");
            status = 1;
        }
    }
    if (domain && dlb_detach_sched_domain(domain) < 0) {
        perror("dlb_detach_sched_domain");
        status = 1;
    }
    if (domain_id >= 0 && dlb_reset_sched_domain(device, domain_id) < 0) {
        perror("dlb_reset_sched_domain");
        status = 1;
    }

    fprintf(csv, "%u,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%s,%u,%u,%" PRIu64 ",%s,%s\n",
           trial_id, ordered ? (delay ? "ordered_held" : "ordered_immediate") : "unordered_held",
           group, ordered ? sn : 0, count, credits, cq, 2 * cq,
           t.attempts, t.sent, t.received, t.forwarded, t.before, t.later,
           stall, delay ? t.delivered - t.before : 0, t.delivered, recovery_us,
           status ? "FAIL" : "PASS", phase);
    if (fflush(csv) == EOF) {
        perror("CSV write");
        return 1;
    }
    return status;
}

static unsigned argument(const char *s, unsigned min, unsigned max)
{
    char *end;
    unsigned long value = strtoul(s, &end, 10);
    return end == s || *end || value < min || value > max ? 0 : value;
}

int main(int argc, char **argv)
{
    unsigned repeats = argc > 1 ? argument(argv[1], 1, 10) : 3;
    unsigned counts[MAX_EVENTS], ncounts = 0;
    if (!repeats || argc > 10)
        goto usage;
    for (int i = 2; i < argc; ++i) {
        unsigned count = argument(argv[i], 2, MAX_EVENTS);
        if (!count)
            goto usage;
        counts[ncounts++] = count;
    }

    /* Keep libdlb diagnostics out of the CSV stream. */
    int csv_fd = dup(STDOUT_FILENO);
    FILE *csv = csv_fd < 0 ? NULL : fdopen(csv_fd, "w");
    if (!csv || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        perror("CSV stream");
        if (csv)
            fclose(csv);
        else if (csv_fd >= 0)
            close(csv_fd);
        return 1;
    }

    dlb_hdl_t device;
    if (dlb_open(1, &device) < 0) {
        perror("dlb_open");
        fclose(csv);
        return 1;
    }
    dlb_resources_t r;
    dlb_dev_cap_t caps;
    unsigned sn[2] = {0};
    int status = 1;
    if (dlb_get_dev_capabilities(device, &caps) < 0 ||
        dlb_get_num_resources(device, &r) < 0) {
        perror("DLB resource query");
        goto close_device;
    }
    if (caps.combined_credits) {
        fprintf(stderr, "Experiment requires DLB 2.0 separate credit pools.\n");
        goto close_device;
    }
    fprintf(stderr, "Available domains=%u LDB queues=%u ports=%u "
            "LDB credits=%u contiguous=%u DIR credits=%u contiguous=%u "
            "event-state entries=%u contiguous=%u\n",
            r.num_sched_domains, r.num_ldb_queues, r.num_ldb_ports,
            r.num_ldb_credits, r.max_contiguous_ldb_credits, r.num_dir_credits,
            r.max_contiguous_dir_credits, r.num_ldb_event_state_entries,
            r.max_contiguous_ldb_event_state_entries);
    for (unsigned g = 0; g < 2; ++g) {
        unsigned occupied;
        if (dlb_get_ldb_sequence_number_allocation(device, g, &sn[g]) < 0 ||
            dlb_get_ldb_sequence_number_occupancy(device, g, &occupied) < 0) {
            perror("sequence-number group query");
            goto close_device;
        }
        fprintf(stderr, "Group %u sequence numbers/queue=%u occupied slots=%u free slots=%u\n",
                g, sn[g], occupied, r.num_sn_slots[g]);
    }
    fputs("trial,mode,group,sequence_numbers,events,ldb_credits,cq_depth,event_state_per_port,"
         "submit_attempts,submitted,worker_received,forwarded,downstream_before_head,"
         "later_forwarded_while_held,stall_operation,downstream_after_head,total_downstream,"
         "recovery_to_final_delivery_us,validation,final_phase\n", csv);

    /* The bundled libdlb transfers software credits in batches of 32.
     * Budget for both queue stages and per-port credit caches. Increase
     * credits, CQ depth and event-state allocation for a second profile.
     */
    int ran = 0;
    status = 0;
    for (unsigned g = 0; g < 2; ++g) {
        if (!r.num_sn_slots[g] || !sn[g] ||
            (g && r.num_sn_slots[0] && sn[0] == sn[g]))
            continue;
        ran = 1;
        unsigned defaults[] = {sn[g] - 1, sn[g], sn[g] + 1, 2 * sn[g]};
        unsigned *workloads = ncounts ? counts : defaults;
        unsigned workloads_count = ncounts ? ncounts : sizeof(defaults) / sizeof(*defaults);
        for (unsigned n = 0; n < workloads_count; ++n) {
            unsigned count = workloads[n];
            for (unsigned profile = 0; profile < 2; ++profile) {
                unsigned credits = 2 * count + EXTRA_CREDITS * (profile + 1);
                unsigned cq = profile ? 32 : 8;
                if ((r.max_contiguous_ldb_credits && credits > r.max_contiguous_ldb_credits) ||
                    2 * cq * PORT_COUNT > r.max_contiguous_ldb_event_state_entries) {
                    fprintf(stderr, "Skipping %u events, credits=%u CQ=%u: insufficient resources\n",
                            count, credits, cq);
                    status = 1;
                    continue;
                }
                for (unsigned trial_id = 1; trial_id <= repeats; ++trial_id) {
                    for (unsigned mode = 0; mode < 3; ++mode) {
                        if (run_trial(csv, device, g, sn[g], count, trial_id, credits,
                                      cq, mode != 2, mode != 1)) {
                            status = 1;
                            goto close_device;
                        }
                    }
                }
            }
        }
    }
    if (!ran) {
        fprintf(stderr, "No available sequence-number allocation.\n");
        status = 1;
    }

close_device:
    if (dlb_close(device) < 0) {
        perror("dlb_close");
        status = 1;
    }
    if (fclose(csv) == EOF) {
        perror("CSV close");
        status = 1;
    }
    return status;

usage:
    fprintf(stderr, "Usage: %s [repeats (1-10) [event_count (2-2048) ...]]\n", argv[0]);
    return 2;
}
