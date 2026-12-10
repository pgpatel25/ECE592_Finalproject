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
    unsigned later;
    unsigned char seen[MAX_EVENTS];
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
            id != t->delivered)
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

struct lane {
    struct trial now, before;
    dlb_port_hdl_t ports[PORT_COUNT];
    int input, output, group;
    unsigned sn, next;
    int held, snapshot;
    enum { SEND_NEXT, RECEIVE_NEXT, FORWARD_NEXT } step;
    const char *stall, *after_a_stall, *group_evidence;
    unsigned during_peer_block, during_peer_block_delivered, after_a_forwarded, after_a_delivered;
    int peer_observed, after_a_observed;
};

static int drain_all(struct lane *lanes, unsigned nlanes)
{
    for (unsigned i = 0; i < nlanes; ++i)
        if (drain(lanes[i].ports[CONSUMER], &lanes[i].now) < 0)
            return -1;
    return 0;
}

enum operation { SUBMIT, RECEIVE, FORWARD };

static int transfer(enum operation op, dlb_port_hdl_t port,
                    struct lane *lanes, unsigned nlanes, dlb_event_t *e, struct trial *t,
                    unsigned timeout_ms)
{
    uint64_t deadline = micros() + timeout_ms * 1000;
    do {
        if (drain_all(lanes, nlanes) < 0)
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

enum mode { INDEPENDENT, SIMULTANEOUS, IMMEDIATE, SINGLE };
static const char *const modes[] = {"independent", "simultaneous", "immediate", "single"};

static int occupancy(dlb_hdl_t device, unsigned slots[2])
{
    for (unsigned g = 0; g < 2; ++g)
        if (dlb_get_ldb_sequence_number_occupancy(device, g, &slots[g]) < 0)
            return -1;
    return 0;
}

/* A timeout preserves the exact pending operation for the next probe. */
static int advance(struct lane *q, struct lane *lanes, unsigned nlanes,
                   int hold_head, unsigned timeout, const char **stall)
{
    if (q->next == q->now.count)
        return 1;

    unsigned id = q->next;
    dlb_port_hdl_t worker = q->ports[id ? WORKER_2 : WORKER_1];
    dlb_event_t e = {0};
    int rc;

    if (q->step == SEND_NEXT) {
        e.send.queue_id = q->input;
        e.send.sched_type = SCHED_ORDERED;
        e.send.udata64 = id;
        rc = transfer(SUBMIT, q->ports[PRODUCER], lanes, nlanes, &e, &q->now, timeout);
        if (rc != 1) {
            *stall = "submit";
            return rc;
        }
        q->step = RECEIVE_NEXT;
    }
    if (q->step == RECEIVE_NEXT) {
        rc = transfer(RECEIVE, worker, lanes, nlanes, &e, &q->now, timeout);
        if (rc != 1) {
            *stall = "worker_receive";
            return rc;
        }
        if (e.recv.error || e.recv.udata64 != id)
            return -1;
        q->step = FORWARD_NEXT;
    }
    if (hold_head && id == 0) {
        q->held = 1;
    } else {
        e = result_event(q->output, id);
        rc = transfer(FORWARD, worker, lanes, nlanes, &e, &q->now, timeout);
        if (rc != 1) {
            *stall = "forward";
            return rc;
        }
        q->now.later += q->held;
    }
    if (id == 0 &&
        (dlb_disable_port_sched(q->ports[WORKER_1]) < 0 ||
         dlb_enable_port_sched(q->ports[WORKER_2]) < 0))
        return -1;
    ++q->next;
    q->step = SEND_NEXT;
    return 1;
}

static int finish_work(struct lane *q, struct lane *lanes, unsigned nlanes)
{
    const char *operation = "none";
    while (q->next < q->now.count) {
        if (advance(q, lanes, nlanes, 0, RECOVERY_MS, &operation) != 1) {
            fprintf(stderr, "Recovery/control failed at %s\n", operation);
            return -1;
        }
    }

    uint64_t deadline = micros() + RECOVERY_MS * 1000;
    while (q->now.delivered < q->now.count && micros() < deadline) {
        if (drain_all(lanes, nlanes) < 0)
            return -1;
        if (q->now.delivered < q->now.count)
            usleep(50);
    }
    return q->now.delivered == q->now.count ? 0 : -1;
}

static int release_head(struct lane *q, struct lane *lanes, unsigned nlanes)
{
    if (drain_all(lanes, nlanes) < 0)
        return -1;
    q->before = q->now;
    q->snapshot = 1;
    if (!q->held || q->before.delivered)
        return -1;
    dlb_event_t e = result_event(q->output, 0);
    if (transfer(FORWARD, q->ports[WORKER_1], lanes, nlanes, &e,
                 &q->now, RECOVERY_MS) != 1)
        return -1;
    q->held = 0;
    return 0;
}

static unsigned fill(struct lane *lanes, unsigned nlanes, unsigned active, int *error)
{
    unsigned blocked = 0;
    while (active) {
        for (unsigned i = 0; i < nlanes; ++i) {
            unsigned bit = 1u << i;
            struct lane *q = &lanes[i];
            if (!(active & bit))
                continue;
            int rc = advance(q, lanes, nlanes, 1, STALL_MS, &q->stall);
            if (rc < 0) {
                *error = 1;
                return blocked;
            }
            if (rc == 0)
                blocked |= bit;
            if (rc == 0 || q->next == q->now.count)
                active &= ~bit;
        }
    }
    return blocked;
}

static int run_trial(FILE *csv, dlb_hdl_t device, const unsigned sn[2],
                     unsigned group_a, unsigned group_b, enum mode mode,
                     unsigned count, unsigned repeat, unsigned credits, unsigned cq)
{
    unsigned nlanes = mode == SINGLE ? 1 : 2;
    unsigned requested[] = {group_a, group_b};
    struct lane lanes[2] = {0};
    dlb_domain_hdl_t domain = NULL;
    int domain_id = -1, status = 1, error = 0;
    unsigned combined = 0, combined_probed = 0;
    const char *phase = "setup";
    dlb_create_sched_domain_t config = {
        .num_ldb_queues = 2 * nlanes,
        .num_ldb_ports = PORT_COUNT * nlanes,
        .num_ldb_event_state_entries = 2 * cq * PORT_COUNT * nlanes,
        .num_ldb_credits = credits,
        .num_dir_credits = DIR_CREDITS,
        .num_ldb_credit_pools = 1,
        .num_dir_credit_pools = 1,
    };
    dlb_create_port_t port = {
        .cq_depth = cq,
        .num_ldb_event_state_entries = 2 * cq,
        .cos_id = DLB_PORT_COS_ID_ANY,
    };
#define CHECK(call) do { if ((call) < 0) { perror(#call); goto cleanup; } } while (0)

    for (unsigned i = 0; i < nlanes; ++i) {
        struct lane *q = &lanes[i];
        q->now.count = count;
        q->now.valid = 1;
        q->group = -1;
        q->group_evidence = "unknown";
        q->sn = sn[requested[i]];
        q->stall = q->after_a_stall = "none";
        ++config.num_sn_slots[requested[i]];
    }
    CHECK(domain_id = dlb_create_sched_domain(device, &config));
    domain = dlb_attach_sched_domain(device, domain_id);
    if (!domain) {
        perror("dlb_attach_sched_domain");
        goto cleanup;
    }
    int ldb_pool, dir_pool;
    CHECK(ldb_pool = dlb_create_ldb_credit_pool(domain, credits));
    CHECK(dir_pool = dlb_create_dir_credit_pool(domain, DIR_CREDITS));
    port.ldb_credit_pool_id = ldb_pool;
    port.dir_credit_pool_id = dir_pool;

    /* Attribute a slot only when one unambiguous occupancy delta is observed. */
    for (unsigned i = 0; i < nlanes; ++i) {
        struct lane *q = &lanes[i];
        unsigned before[2], after[2];
        int have_before = occupancy(device, before) == 0;
        dlb_create_ldb_queue_t args = {.num_sequence_numbers = q->sn};
        CHECK(q->input = dlb_create_ldb_queue(domain, &args));
        if (occupancy(device, after) == 0 && have_before) {
            for (unsigned g = 0; g < 2; ++g)
                if (after[g] == before[g] + 1 && after[1 - g] == before[1 - g] &&
                    config.num_sn_slots[g] && sn[g] == q->sn) {
                    q->group = g;
                    q->group_evidence = "occupancy_delta";
                }
        }
        if (q->group < 0 && (!config.num_sn_slots[1 - requested[i]] ||
                             sn[1 - requested[i]] != q->sn)) {
            q->group = requested[i];
            q->group_evidence = "only_eligible_group";
        }
        args.num_sequence_numbers = 0;
        CHECK(q->output = dlb_create_ldb_queue(domain, &args));
        for (unsigned j = 0; j < PORT_COUNT; ++j) {
            int id;
            CHECK(id = dlb_create_ldb_port(domain, &port));
            q->ports[j] = dlb_attach_ldb_port(domain, id);
            if (!q->ports[j]) {
                perror("dlb_attach_ldb_port");
                goto cleanup;
            }
        }
        CHECK(dlb_link_queue(q->ports[WORKER_1], q->input, 0));
        CHECK(dlb_link_queue(q->ports[WORKER_2], q->input, 0));
        CHECK(dlb_link_queue(q->ports[CONSUMER], q->output, 0));
    }
    CHECK(dlb_launch_domain_alert_thread(domain, NULL, NULL));
    CHECK(dlb_start_sched_domain(domain));
    for (unsigned i = 0; i < nlanes; ++i)
        CHECK(dlb_disable_port_sched(lanes[i].ports[WORKER_2]));

    struct lane *a = &lanes[0], *b = &lanes[1];
    phase = "fill";
    if (mode == IMMEDIATE) {
        for (unsigned id = 0; id < count; ++id)
            for (unsigned i = 0; i < nlanes; ++i)
                if (advance(&lanes[i], lanes, nlanes, 0, RECOVERY_MS, &lanes[i].stall) != 1)
                    goto cleanup;
    } else {
        unsigned blocked = fill(lanes, nlanes, mode == SIMULTANEOUS ? 3 : 1, &error);
        if (error || drain_all(lanes, nlanes) < 0)
            goto cleanup;
        if (mode == SIMULTANEOUS) {
            combined_probed = blocked == 3;
            a->peer_observed = !!(blocked & 2);
            b->peer_observed = !!(blocked & 1);
            /* Probe each timed-out operation with both heads still held.
             * For a peer that finished its workload, report no extra work available.
             */
            for (unsigned i = 0; i < 2; ++i) {
                struct lane *q = &lanes[i];
                if (q->peer_observed && q->next < count) {
                    unsigned prior = q->now.forwarded;
                    const char *probe = "none";
                    if (advance(q, lanes, nlanes, 1, STALL_MS, &probe) < 0)
                        goto cleanup;
                    q->during_peer_block = q->now.forwarded - prior;
                } else {
                    q->peer_observed = 0;
                }
            }
            combined = 2 + a->now.later + b->now.later;
            combined_probed &= a->now.later == a->now.received - 1 &&
                               b->now.later == b->now.received - 1;
            /* A successful retry means that the original plateau was transient. */
            combined_probed &= !a->during_peer_block && !b->during_peer_block;
        }
        if (mode == INDEPENDENT) {
            phase = "b_while_a_held";
            b->peer_observed = !!(blocked & 1);
            if (finish_work(b, lanes, nlanes) < 0)
                goto cleanup;
            if (b->peer_observed) {
                b->during_peer_block = b->now.forwarded;
                b->during_peer_block_delivered = b->now.delivered;
            }
        }

        phase = "recover_a";
        unsigned b_forwarded = b->now.forwarded, b_delivered = b->now.delivered;
        if (release_head(a, lanes, nlanes) < 0 || finish_work(a, lanes, nlanes) < 0)
            goto cleanup;
        if (mode == SIMULTANEOUS) {
            phase = "probe_b_after_a";
            b->after_a_observed = b->next < count;
            /* B's head stays held while testing whether freeing A opens B's window. */
            if (b->after_a_observed) {
                int rc = advance(b, lanes, nlanes, 1, STALL_MS, &b->after_a_stall);
                if (rc < 0)
                    goto cleanup;
            }
            if (drain_all(lanes, nlanes) < 0)
                goto cleanup;
            b->after_a_forwarded = b->now.forwarded - b_forwarded;
            b->after_a_delivered = b->now.delivered - b_delivered;
            phase = "recover_b";
            if (release_head(b, lanes, nlanes) < 0)
                goto cleanup;
        }
    }

    phase = "validate";
    for (unsigned i = 0; i < nlanes; ++i) {
        struct lane *q = &lanes[i];
        if (finish_work(q, lanes, nlanes) < 0 || q->now.sent != count ||
            q->now.received != count || q->now.forwarded != count ||
            q->now.delivered != count || !q->now.valid)
            goto cleanup;
    }
    uint64_t deadline = micros() + QUIET_MS * 1000;
    do {
        if (drain_all(lanes, nlanes) < 0)
            goto cleanup;
        usleep(50);
    } while (micros() < deadline);
    status = 0;
    phase = "complete";

cleanup:
    for (unsigned i = 0; i < nlanes; ++i)
        for (int j = PORT_COUNT - 1; j >= 0; --j)
            if (lanes[i].ports[j] && dlb_detach_port(lanes[i].ports[j]) < 0) {
                perror("dlb_detach_port");
                status = 1;
            }
    if (domain && dlb_detach_sched_domain(domain) < 0) {
        perror("dlb_detach_sched_domain");
        status = 1;
    }
    if (domain_id >= 0 && dlb_reset_sched_domain(device, domain_id) < 0) {
        perror("dlb_reset_sched_domain");
        status = 1;
    }

    for (unsigned i = 0; i < nlanes; ++i) {
        struct lane *q = &lanes[i];
        fprintf(csv, "%u,%s,%u,%u,%c,%d,%s,%u,%u,%u,%u,%u,"
                "%d,%u,%u,%u,%u,%u,%s,%d,%u,%u,%d,%s,%u,%u,"
                "%u,%u,%u,%u,%u,%u,%s,%s\n",
                repeat, modes[mode], group_a, group_b, 'A' + i, q->group, q->group_evidence, q->sn,
                count, credits, cq, 2 * cq, q->snapshot, q->before.sent,
                q->before.received, q->before.forwarded, q->before.delivered,
                q->now.later, q->stall, q->peer_observed, q->during_peer_block,
                q->during_peer_block_delivered, q->after_a_observed, q->after_a_stall, q->after_a_forwarded,
                q->after_a_delivered, combined, combined_probed, q->now.sent,
                q->now.received, q->now.forwarded, q->now.delivered,
                status ? "FAIL" : "PASS", phase);
    }
    if (fflush(csv) == EOF) {
        perror("CSV write");
        return 1;
    }
    if (status)
        fprintf(stderr, "Trial failed at %s\n", phase);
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
    unsigned count = argc > 2 ? argument(argv[2], 2, MAX_EVENTS) : 0;
    if (!repeats || argc > 3 || (argc > 2 && !count)) {
        fprintf(stderr, "Usage: %s [repeats (1-10) [events per queue (2-2048)]]\n", argv[0]);
        return 2;
    }

    /* Preserve stdout for CSV and route libdlb diagnostics to stderr. */
    int fd = dup(STDOUT_FILENO);
    FILE *csv = fd < 0 ? NULL : fdopen(fd, "w");
    if (!csv || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        perror("CSV stream");
        if (csv)
            fclose(csv);
        else if (fd >= 0)
            close(fd);
        return 1;
    }
    fputs("trial,test,requested_group_a,requested_group_b,queue,actual_group,group_evidence,"
          "sequence_numbers,events,ldb_credits,cq_depth,event_state_per_port,"
          "pre_release_sampled,pre_release_submitted,pre_release_received,pre_release_forwarded,"
          "pre_release_delivered,later_forwarded_while_held,stall_operation,peer_block_probed,"
          "forwarded_while_peer_blocked,delivered_while_peer_blocked,a_release_probe,"
          "stall_after_a_release,forwarded_after_a_release_with_b_held,"
          "delivered_after_a_release_with_b_held,combined_held_window,combined_boundary_probed,"
          "final_submitted,final_received,final_forwarded,final_delivered,validation,final_phase\n", csv);

    dlb_hdl_t device = NULL;
    dlb_dev_cap_t caps;
    dlb_resources_t r;
    unsigned sn[2], used[2];
    int status = 1, ran = 0, ran_dual = 0;
    if (dlb_open(1, &device) < 0 || dlb_get_dev_capabilities(device, &caps) < 0 ||
        dlb_get_num_resources(device, &r) < 0 || occupancy(device, used) < 0) {
        perror("DLB device 1 resource query");
        goto cleanup;
    }
    if (caps.combined_credits) {
        fprintf(stderr, "Expected DLB 2.0 separate credit pools\n");
        goto cleanup;
    }
    for (unsigned g = 0; g < 2; ++g) {
        if (dlb_get_ldb_sequence_number_allocation(device, g, &sn[g]) < 0) {
            perror("sequence-number allocation");
            goto cleanup;
        }
        fprintf(stderr, "Group %u: %u sequence numbers/queue, %u occupied, %u free slots\n",
                g, sn[g], used[g], r.num_sn_slots[g]);
    }
    fprintf(stderr, "Available domains=%u queues=%u ports=%u contiguous LDB credits=%u "
            "DIR credits=%u event-state entries=%u\n", r.num_sched_domains, r.num_ldb_queues,
            r.num_ldb_ports, r.max_contiguous_ldb_credits, r.max_contiguous_dir_credits,
            r.max_contiguous_ldb_event_state_entries);

    const unsigned configurations[][2] = {{0, 0}, {1, 1}, {0, 1}};
    for (unsigned c = 0; c < sizeof(configurations) / sizeof(*configurations); ++c) {
        unsigned a = configurations[c][0], b = configurations[c][1];
        unsigned workload = count ? count : 1 + (sn[a] > sn[b] ? sn[a] : sn[b]);
        for (enum mode mode = INDEPENDENT; mode <= SINGLE; ++mode) {
            if (mode == SINGLE && a != b)
                continue;
            unsigned nlanes = mode == SINGLE ? 1 : 2;
            unsigned slots_a = mode != SINGLE && a == b ? 2 : 1;
            if (r.num_sn_slots[a] < slots_a || !sn[a] ||
                (nlanes == 2 && a != b && (!r.num_sn_slots[b] || !sn[b]))) {
                fprintf(stderr, "Skipping %s groups %u/%u: no matching free slots\n",
                        modes[mode], a, b);
                continue;
            }

            /* Keep credit demand below allocation even with both windows held
             * and libdlb's 32-credit per-port batching.
             */
            for (unsigned profile = 0; profile < 2; ++profile) {
                unsigned cq = profile ? 32 : 8;
                unsigned credits = 2 * nlanes * workload + EXTRA_CREDITS * (profile + 1);
                if (workload > MAX_EVENTS || !r.num_sched_domains ||
                    r.num_ldb_queues < 2 * nlanes || r.num_ldb_ports < PORT_COUNT * nlanes ||
                    r.max_contiguous_ldb_credits < credits ||
                    r.max_contiguous_dir_credits < DIR_CREDITS ||
                    r.max_contiguous_ldb_event_state_entries < 2 * cq * PORT_COUNT * nlanes) {
                    fprintf(stderr, "Insufficient resources for %s groups %u/%u, "
                            "events=%u credits=%u CQ=%u\n",
                            modes[mode], a, b, workload, credits, cq);
                    goto cleanup;
                }
                for (unsigned repeat = 1; repeat <= repeats; ++repeat)
                    if (run_trial(csv, device, sn, a, b, mode, workload, repeat, credits, cq))
                        goto cleanup;
                ran = 1;
                ran_dual |= nlanes == 2;
            }
        }
    }
    if (!ran || !ran_dual)
        fprintf(stderr, "Insufficient sequence-number slots for a two-queue trial\n");
    status = !(ran && ran_dual);

cleanup:
    if (device && dlb_close(device) < 0) {
        perror("dlb_close");
        status = 1;
    }
    if (fclose(csv) == EOF) {
        perror("CSV close");
        status = 1;
    }
    return status;
}
