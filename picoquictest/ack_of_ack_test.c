/*
* Author: Christian Huitema
* Copyright (c) 2017, Private Octopus, Inc.
* All rights reserved.
*
* Permission to use, copy, modify, and distribute this software for any
* purpose with or without fee is hereby granted, provided that the above
* copyright notice and this permission notice appear in all copies.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
* ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
* WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL Private Octopus, Inc. BE LIABLE FOR ANY
* DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
* (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
* LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
* ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
* (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
* SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include "picoquic_internal.h"
#include <stdlib.h>

/*
 * The purpose of the ACK of ACK logic is to prune the sack list from blocks that
 * have already been notified to the peer, in an ACK that the peer has acknowledged.
 *
 * Suppose the simplest case: ACK list says "1-9", previous ACK was saying "1-8", 
 * ACK list will now be saying "9-9".
 *
 * More complex case: ACK list says "1-3","5-6", "8-9". ACK says "1-3", "5-6", new list
 * should say "0-9".
 *
 * Special case: ACK list says "1-6","8-9", ACK says "1-3", "5-6", new list should say?
 * (Probably "1-6","8-9").
 *
 * Note that there is little concern about leaving holes -- they are unlikely to
 * be filled later. But we don't want to create extra fragmentation. Sack ranges 
 * should only be pruned if there is an exact match, or if the ack range matched the
 * tail of the "largest" range.
 */

typedef struct st_test_ack_range_t {
    uint64_t start_of_sack_range;
    uint64_t end_of_sack_range;
} test_ack_range_t;

static const test_ack_range_t test_range_in_1[] = {
    { 1, 9 }
};

static const test_ack_range_t test_range_ack_1[] = {
    { 1, 8 }
};

static const test_ack_range_t test_range_res_1[] = {
    { 9, 9 }
};

static const test_ack_range_t test_range_in_2[] = {
    { 8, 9 }, { 5, 6 }, { 1, 3 },
};

static const test_ack_range_t test_range_ack_2[] = {
    { 5, 6 }, { 1, 3 },
};

static const test_ack_range_t test_range_res_2[] = {
    { 8, 9 }
};

static const test_ack_range_t test_range_in_3[] = {
    { 8, 9 }, { 1, 6 }
};

static const test_ack_range_t test_range_ack_3[] = {
    { 5, 6 }, { 1, 3 }
};

static const test_ack_range_t test_range_res_3[] = {
    { 8, 9 }, { 1, 6 }
};

typedef struct st_test_ack_of_ack_t {
    char const* test_name;
    test_ack_range_t const* initial;
    size_t nb_initial;
    test_ack_range_t const* ack;
    size_t nb_ack;
    test_ack_range_t const* result;
    size_t nb_result;
} test_ack_of_ack_t;

static const test_ack_of_ack_t test_ack_of_ack_list[] = {
    { "simple",
        test_range_in_1, sizeof(test_range_in_1) / sizeof(test_ack_range_t),
        test_range_ack_1, sizeof(test_range_ack_1) / sizeof(test_ack_range_t),
        test_range_res_1, sizeof(test_range_res_1) / sizeof(test_ack_range_t)},
    { "two ranges",
        test_range_in_2, sizeof(test_range_in_2) / sizeof(test_ack_range_t),
        test_range_ack_2, sizeof(test_range_ack_2) / sizeof(test_ack_range_t),
        test_range_res_2, sizeof(test_range_res_2) / sizeof(test_ack_range_t)},
    { "no op",
        test_range_in_3, sizeof(test_range_in_3) / sizeof(test_ack_range_t),
        test_range_ack_3, sizeof(test_range_ack_3) / sizeof(test_ack_range_t),
        test_range_res_3, sizeof(test_range_res_3) / sizeof(test_ack_range_t)}
};

/*
 * Fill a structured SACK list from a test range 
 */

static int fill_test_sack_list(picoquic_sack_list_t* sack_list,
    test_ack_range_t const* ranges, size_t nb_ranges)
{
    int ret = 0;
    for (size_t i = 0; ret == 0 &&  i < nb_ranges; i++) {
        ret = picoquic_sack_insert_item(sack_list, ranges[i].start_of_sack_range, ranges[i].end_of_sack_range, 0);
    }
    return ret;
}

/*
 * Compare a structured list to a test range
 */

static int cmp_test_sack_list(picoquic_sack_list_t* sack_list,
    test_ack_range_t const* ranges, size_t nb_ranges)
{
    size_t nb_compared = 0;
    picoquic_sack_item_t* sack_head = picoquic_sack_last_item(sack_list);
    picoquic_sack_item_t* next = sack_head;

    for (size_t i = 0; i < nb_ranges; i++) {
        if (next->start_of_sack_range != ranges[i].start_of_sack_range || next->end_of_sack_range != ranges[i].end_of_sack_range) {
            break;
        }

        nb_compared++;

        next = picoquic_sack_previous_item(next);

        if (next == NULL) {
            break;
        }
    }

    return (next == NULL && nb_compared == nb_ranges) ? 0 : -1;
}

static size_t build_test_ack(test_ack_range_t const* ranges, size_t nb_ranges,
    uint8_t* bytes, size_t bytes_max)
{
    size_t byte_index = 0;
    uint64_t ack_range = 0;

    /* Encode the first byte */
    bytes[byte_index++] = picoquic_frame_type_ack;
    /* Encode the largest seen */
    byte_index += picoquic_varint_encode(bytes + byte_index, bytes_max - byte_index, ranges[0].end_of_sack_range);
    /* Set the ACK delay to zero for these tests */
    byte_index += picoquic_varint_encode(bytes + byte_index, bytes_max - byte_index, 0);
    /* Encode the number of blocks -- assume nb_ranges always lower than 64 */
    bytes[byte_index++] = (uint8_t)(nb_ranges - 1);
    /* Encode the size of the first ack range */
    ack_range = ranges[0].end_of_sack_range - ranges[0].start_of_sack_range;
    byte_index += picoquic_varint_encode(bytes + byte_index, bytes_max - byte_index, ack_range);
    /* Encode each of the ack block items */
    for (size_t i = 1; i < nb_ranges && byte_index + 5 < bytes_max; i++) {
        uint64_t gap = ranges[i - 1].start_of_sack_range - ranges[i].end_of_sack_range - 2;
        byte_index += picoquic_varint_encode(bytes + byte_index, bytes_max - byte_index, gap);
        ack_range = ranges[i].end_of_sack_range - ranges[i].start_of_sack_range;
        byte_index += picoquic_varint_encode(bytes + byte_index, bytes_max - byte_index, ack_range);
    }
    return byte_index;
}

/*
 * Single sample test.
 */
static int ack_of_ack_do_one_test(test_ack_of_ack_t const* sample)
{
    int ret = 0;
    picoquic_sack_list_t sack_list;
    uint8_t ack[1024];
    size_t consumed;

    picoquic_sack_list_init(&sack_list);

    if (ret == 0) {
        ret = fill_test_sack_list(&sack_list, sample->initial, sample->nb_initial);
    }

    if (ret == 0) {
        size_t ack_length = build_test_ack(sample->ack, sample->nb_ack, ack, sizeof(ack));
        ret = picoquic_process_ack_of_ack_frame(&sack_list, ack, ack_length, &consumed, 0);
    }

    if (ret == 0) {
        ret = cmp_test_sack_list(&sack_list, sample->result, sample->nb_result);
    }
    else {
        DBG_PRINTF("ack of ack, ret=%d", ret);
    }

    picoquic_sack_list_free(&sack_list);

    return ret;
}

/*
 * Perform the whole set of range tests 
 */

int ack_of_ack_test(void)
{
    int ret = 0;

    for (size_t i = 0; i < sizeof(test_ack_of_ack_list) / sizeof(test_ack_of_ack_t); i++) {
        ret = ack_of_ack_do_one_test(&test_ack_of_ack_list[i]);

        if (ret != 0) {
            break;
        }
    }

    return ret;
}

/* ACK counters belong to the acknowledged send path even when the ACK arrives
 * on another path. Observe the real producer and forward unchanged to real BBR. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "picoquic_bbr.h"
extern void picoquic_record_ack_packet_data(picoquic_packet_data_t*, picoquic_packet_t*);
extern void process_decoded_packet_data(picoquic_cnx_t*, picoquic_path_t*, int, int, uint64_t, picoquic_packet_data_t*);
static picoquic_per_ack_state_t captured;
static picoquic_path_t* notified_path;
static unsigned int notifications;
static void observe_then_real_bbr(picoquic_cnx_t* cnx, picoquic_path_t* path,
    picoquic_congestion_notification_t event, picoquic_per_ack_state_t* ack, uint64_t now) {
    if (event == picoquic_congestion_notification_acknowledgement) {
        captured = *ack; notified_path = path; notifications++;
    }
    picoquic_bbr_algorithm->alg_notify(cnx, path, event, ack, now);
}
static int ack_path_lineage_case(int cross_path) {
    picoquic_quic_t* quic = calloc(1, sizeof(*quic));
    picoquic_cnx_t* cnx = calloc(1, sizeof(*cnx));
    picoquic_path_t* paths[2] = {calloc(1, sizeof(picoquic_path_t)), calloc(1, sizeof(picoquic_path_t))};
    if (!quic || !cnx || !paths[0] || !paths[1]) return 90;
    quic->use_predictable_random = 1;
    cnx->quic = quic; cnx->path = paths; cnx->nb_paths = 2;
    cnx->is_multipath_enabled = 1; cnx->client_mode = 1; cnx->cnx_state = picoquic_state_ready;
    picoquic_congestion_algorithm_t observed_bbr = *picoquic_bbr_algorithm;
    observed_bbr.alg_notify = observe_then_real_bbr; cnx->congestion_alg = &observed_bbr;
    for (int i = 0; i < 2; i++) {
        paths[i]->cnx = cnx; paths[i]->send_mtu = 1500; paths[i]->cwin = 12000;
        paths[i]->rtt_is_initialized = 1; paths[i]->rtt_sample = 50000;
        paths[i]->rtt_min = 50000; paths[i]->smoothed_rtt = 50000;
        paths[i]->retransmit_timer = 150000; paths[i]->pkt_ctx.highest_acknowledged = 10;
        observed_bbr.alg_init(paths[i], NULL, 1000);
    }
    // Two ordinary independent path counters; no wrapped or absurd input is assigned.
    paths[0]->delivered = cross_path == 2 ? 200000 : 2000;
    paths[0]->total_bytes_lost = cross_path == 2 ? 5000 : 0;
    paths[1]->delivered = 100000; paths[1]->total_bytes_lost = 2000;
    picoquic_packet_t packet = {0};
    packet.send_path = paths[1]; packet.send_time = 100000; packet.length = 1000;
    packet.delivered_prior = 99000; packet.delivered_time_prior = 90000;
    packet.delivered_sent_prior = 85000; packet.lost_prior = 1000; packet.inflight_prior = 6000;
    packet.delivered_app_limited = 1; packet.sent_cwin_limited = 0;
    picoquic_packet_data_t data = {0};
    picoquic_record_ack_packet_data(&data, &packet);
    if (data.nb_path_ack != 1 || data.path_ack[0].acked_path != paths[1]) return 91;
    memset(&captured, 0, sizeof(captured)); notifications = 0; notified_path = NULL;
    process_decoded_packet_data(cnx, paths[cross_path ? 0 : 1], picoquic_epoch_1rtt,
        picoquic_packet_context_application, 150000, &data);
    int valid = notifications == 1 && notified_path == paths[1]
        && captured.nb_bytes_delivered_since_packet_sent == 1000
        && captured.nb_bytes_lost_since_packet_sent == 1000;
    printf("NATIVE_ACK_PRODUCER cross_path=%d notifications=%u acked_path_match=%d expected_delivered=1000 actual_delivered=%" PRIu64
        " expected_lost=1000 actual_lost=%" PRIu64 " app_limited=%u native_cwnd=%" PRIu64 " native_bandwidth=%" PRIu64 " native_pacing=%" PRIu64 " valid=%d\n",
        cross_path, notifications, notified_path == paths[1], captured.nb_bytes_delivered_since_packet_sent,
        captured.nb_bytes_lost_since_packet_sent, captured.is_app_limited,
        paths[1]->cwin, paths[1]->bandwidth_estimate, paths[1]->pacing.rate, valid);
    for (int i = 0; i < 2; i++) { observed_bbr.alg_delete(paths[i]); free(paths[i]); }
    free(cnx); free(quic); return valid ? 0 : 1;
}
int ack_path_lineage_test(void)
{
    int same = ack_path_lineage_case(0);
    int cross_below = ack_path_lineage_case(1);
    int cross_above = ack_path_lineage_case(2);
    return same != 0 ? same : (cross_below != 0 ? cross_below : cross_above);
}
