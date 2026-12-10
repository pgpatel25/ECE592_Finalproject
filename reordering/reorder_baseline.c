/* SPDX-License-Identifier: BSD-3-Clause */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

#include "dlb.h"

enum { PRODUCER, WORKER_1, WORKER_2, CONSUMER, PORT_COUNT };
enum { CQ_DEPTH = 8, CREDITS = 128, POLLS = 5000 };

/* Retry single-event operations only while they report zero progress. */
static int transfer(int (*op)(dlb_port_hdl_t, uint32_t, dlb_event_t *),
                    dlb_port_hdl_t port, dlb_event_t *event)
{
    for (int i = 0; i < POLLS; ++i) {
        int count = op(port, 1, event);
        if (count != 0)
            return count < 0 ? -1 : 0;
        usleep(1000);
    }
    errno = ETIMEDOUT;
    return -1;
}

static int receive(dlb_port_hdl_t port, uint32_t n, dlb_event_t *event)
{
    return dlb_recv(port, n, false, event);
}

static int expect_event(dlb_port_hdl_t port, uint64_t id, dlb_event_t *event)
{
    if (transfer(receive, port, event) < 0) {
        perror("dlb_recv");
        return -1;
    }
    if (event->recv.error || event->recv.udata64 != id) {
        fprintf(stderr, "Expected event %" PRIu64 ", received %" PRIu64
                " (hardware error %u)\n", id, event->recv.udata64,
                (unsigned)event->recv.error);
        return -1;
    }
    return 0;
}

int main(void)
{
    dlb_hdl_t device = NULL;
    dlb_domain_hdl_t domain = NULL;
    dlb_port_hdl_t ports[PORT_COUNT] = {0};
    dlb_dev_cap_t caps = {0};
    dlb_resources_t resources = {0};
    dlb_create_sched_domain_t config = {
        .num_ldb_queues = 2,
        .num_ldb_ports = PORT_COUNT,
        .num_ldb_event_state_entries = 2 * CQ_DEPTH * PORT_COUNT,
        .num_ldb_credits = CREDITS,
        .num_dir_credits = CREDITS,
        .num_ldb_credit_pools = 1,
        .num_dir_credit_pools = 1,
    };
    dlb_create_ldb_queue_t queue = {0};
    dlb_create_port_t port = {
        .cq_depth = CQ_DEPTH,
        .num_ldb_event_state_entries = 2 * CQ_DEPTH,
        .cos_id = DLB_PORT_COS_ID_ANY,
    };
    int domain_id = -1;
    int status = 1;

    /* Report the failing operation and unwind any resources already acquired. */
#define CHECK(call) do {                                                      \
        if ((call) < 0) {                                                     \
            perror(#call);                                                    \
            goto cleanup;                                                     \
        }                                                                     \
    } while (0)

    /* Reserve one slot from an existing sequence-number group on DLB 2.0. */
    CHECK(dlb_open(0, &device));
    CHECK(dlb_get_dev_capabilities(device, &caps));
    if (caps.combined_credits) {
        fprintf(stderr, "This demo requires DLB 2.0 separate credit pools.\n");
        goto cleanup;
    }
    CHECK(dlb_get_num_resources(device, &resources));
    unsigned group = resources.num_sn_slots[0] ? 0 : 1;
    if (!resources.num_sn_slots[group]) {
        fprintf(stderr, "No free DLB sequence-number slots.\n");
        goto cleanup;
    }
    CHECK(dlb_get_ldb_sequence_number_allocation(
        device, group, &queue.num_sequence_numbers));
    config.num_sn_slots[group] = 1;
    CHECK(domain_id = dlb_create_sched_domain(device, &config));
    domain = dlb_attach_sched_domain(device, domain_id);
    if (!domain) {
        perror("dlb_attach_sched_domain");
        goto cleanup;
    }

    /* Use an ordered input queue and one result queue with a single consumer. */
    int ldb_pool, dir_pool, input_queue, result_queue;
    CHECK(ldb_pool = dlb_create_ldb_credit_pool(domain, CREDITS));
    CHECK(dir_pool = dlb_create_dir_credit_pool(domain, CREDITS));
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

    /* Stage the two worker receives on distinct ports for repeatability.
     * Worker 1 keeps event 1 outstanding while worker 2 receives event 2.
     */
    dlb_event_t work[2];
    for (int id = 1; id <= 2; ++id) {
        dlb_event_t event = {0};
        event.send.queue_id = input_queue;
        event.send.sched_type = SCHED_ORDERED;
        event.send.udata64 = id;
        CHECK(transfer(dlb_send, ports[PRODUCER], &event));
        printf("Submitted event %d\n", id);
        if (expect_event(ports[id == 1 ? WORKER_1 : WORKER_2], id,
                         &work[id - 1]) < 0)
            goto cleanup;
        if (id == 1) {
    CHECK(dlb_disable_port_sched(ports[WORKER_1]));
    CHECK(dlb_enable_port_sched(ports[WORKER_2]));
        }
    }

    /* Forward in reverse order. A common atomic flow keeps the results in
     * the order in which the hardware reorder stage delivers them.
     */
    for (int id = 2; id >= 1; --id) {
        dlb_event_t result = {0};
        result.send.queue_id = result_queue;
        result.send.sched_type = SCHED_ATOMIC;
        result.send.flow_id = 1;
        result.send.udata64 = work[id - 1].recv.udata64;
        CHECK(transfer(dlb_forward, ports[id == 1 ? WORKER_1 : WORKER_2],
                       &result));
        printf("Worker %d completed event %d\n", id, id);
    }

    /* Validate delivery directly from the consumer port, without sorting. */
    for (int id = 1; id <= 2; ++id) {
        dlb_event_t event;
        if (expect_event(ports[CONSUMER], id, &event) < 0)
            goto cleanup;
        printf("Consumer received event %" PRIu64 "\n", event.recv.udata64);
        int released;
        CHECK(released = dlb_release(ports[CONSUMER], 1));
        if (released != 1) {
            fprintf(stderr, "Consumer could not release event %d.\n", id);
            goto cleanup;
        }
    }
    for (int i = 0; i < 100; ++i) {
        dlb_event_t extra;
        int count;
        CHECK(count = dlb_recv(ports[CONSUMER], 1, false, &extra));
        if (count != 0) {
            fprintf(stderr, "Unexpected extra event %" PRIu64 "\n",
                    extra.recv.udata64);
            goto cleanup;
        }
        usleep(1000);
    }
    status = 0;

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
    if (device && dlb_close(device) < 0) {
        perror("dlb_close");
        status = 1;
    }
    if (status == 0)
        puts("PASS: received both events in submission order with no extras.");
    return status;
}
