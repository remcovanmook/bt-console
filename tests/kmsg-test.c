// SPDX-License-Identifier: GPL-2.0-or-later
/* Unit tests of src/kmsg.c: the record format, the level filter, losses. "make check" runs them. */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "../src/kmsg.h"

static int fails;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL  %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

static void expect_queue(struct kmsg *k, const char *want)
{
	size_t n = kmsg_pending(k);

	if (n != strlen(want) || memcmp(k->q + k->off, want, n)) {
		printf("FAIL  queue is \"%.*s\", not \"%s\"\n", (int)n, k->q + k->off, want);
		fails++;
	}
	kmsg_sent(k, n);
}

static void rec(struct kmsg *k, const char *r)
{
	kmsg_record(k, r, strlen(r), 0);
}

int main(void)
{
	char out[KMSG_LINE_MAX];
	unsigned long long seq = 0;
	struct kmsg k;
	ssize_t n;

	/* levels */
	CHECK(kmsg_parse_level("warn") == 4);
	CHECK(kmsg_parse_level("WARNING") == 4);
	CHECK(kmsg_parse_level("err") == 3);
	CHECK(kmsg_parse_level("error") == 3);
	CHECK(kmsg_parse_level("emerg") == 0);
	CHECK(kmsg_parse_level("debug") == 7);
	CHECK(kmsg_parse_level("5") == 5);
	CHECK(kmsg_parse_level("8") == -1);
	CHECK(kmsg_parse_level("loud") == -1);
	CHECK(kmsg_parse_level("") == -1);

	/* the format: KEY=VAL lines go */
	n = kmsg_format("6,339,5140900,-;NET: Registered protocol family 10\n SUBSYSTEM=net\n DEVICE=+net:lo\n",
			strlen("6,339,5140900,-;NET: Registered protocol family 10\n SUBSYSTEM=net\n DEVICE=+net:lo\n"),
			7, &seq, out, sizeof(out));
	CHECK(n > 0 && !strncmp(out, "[    5.140900] NET: Registered protocol family 10\r\n", n));
	CHECK(seq == 339);
	/* the facility is above the level: 12 = user (1 << 3) + warning */
	n = kmsg_format("12,7,1000001,-;test\n", 20, 4, &seq, out, sizeof(out));
	CHECK(n > 0 && !strncmp(out, "[    1.000001] test\r\n", n));
	CHECK(seq == 7);
	/* a long uptime, a flag, no trailing newline */
	n = kmsg_format("3,1,123456789012,c;x", 20, 7, &seq, out, sizeof(out));
	CHECK(n > 0 && !strncmp(out, "[123456.789012] x\r\n", n));
	/* filtered: info with warn as the limit; seq still read */
	n = kmsg_format("6,42,0,-;quiet\n", 15, 4, &seq, out, sizeof(out));
	CHECK(n == 0 && seq == 42);
	/* not records */
	CHECK(kmsg_format("garbage", 7, 7, &seq, out, sizeof(out)) < 0);
	CHECK(kmsg_format("6,1,2", 5, 7, &seq, out, sizeof(out)) < 0);
	CHECK(kmsg_format("6,1,2,-", 7, 7, &seq, out, sizeof(out)) < 0);
	/* a line too long for OUT is cut, and still ends in CRLF */
	{
		char big[3000], small[64];

		memcpy(big, "4,9,0,-;", 8);
		memset(big + 8, 'a', sizeof(big) - 8);
		n = kmsg_format(big, sizeof(big), 7, &seq, small, sizeof(small));
		CHECK(n == (ssize_t)sizeof(small) && !memcmp(small + n - 2, "\r\n", 2));
	}

	/* the queue, with the level filter */
	memset(&k, 0, sizeof(k));
	k.fd = -1;
	k.level = 4;
	k.live = 1;
	rec(&k, "4,10,1000000,-;one\n");
	rec(&k, "6,11,1000000,-;not shown\n");
	rec(&k, "3,12,2000000,-;two\n");
	expect_queue(&k, "[    1.000000] one\r\n[    2.000000] two\r\n");
	CHECK(k.lost == 0);

	/* EPIPE: the gap in the sequence numbers is the count */
	kmsg_record(&k, NULL, -1, EPIPE);
	rec(&k, "4,20,3000000,-;after\n");
	expect_queue(&k, "[kmsg: 7 lost]\r\n[    3.000000] after\r\n");
	rec(&k, "4,21,3000000,-;next\n");
	expect_queue(&k, "[    3.000000] next\r\n");

	/* EPIPE before any record: no count to give */
	memset(&k, 0, sizeof(k));
	k.fd = -1;
	k.level = 7;
	k.live = 1;
	kmsg_record(&k, NULL, -1, EPIPE);
	rec(&k, "4,500,0,-;first\n");
	expect_queue(&k, "[kmsg: some lost]\r\n[    0.000000] first\r\n");

	/* the link behind: a full queue drops lines and counts them */
	memset(&k, 0, sizeof(k));
	k.fd = -1;
	k.level = 7;
	k.live = 1;
	{
		char r[200];
		unsigned i, queued;

		for (i = 0; i < 200; i++) {
			snprintf(r, sizeof(r), "4,%u,0,-;%0100u\n", i, i);
			rec(&k, r);
		}
		queued = kmsg_pending(&k) / strlen("[    0.000000] \r\n" "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000");
		CHECK(queued > 0 && queued < 200);
		CHECK(k.lost == 200 - queued);
		kmsg_sent(&k, kmsg_pending(&k));
		rec(&k, "4,200,0,-;back\n");
		{
			char want[64];

			snprintf(want, sizeof(want), "[kmsg: %u lost]\r\n[    0.000000] back\r\n", 200 - queued);
			expect_queue(&k, want);
		}
	}

	/* a line half sent is kept whole: compacting doesn't move it */
	memset(&k, 0, sizeof(k));
	k.fd = -1;
	k.level = 7;
	k.live = 1;
	rec(&k, "4,1,0,-;abc\n");
	kmsg_sent(&k, 5);
	CHECK(kmsg_mid_line(&k));
	rec(&k, "4,2,0,-;def\n");
	expect_queue(&k, "0.000000] abc\r\n[    0.000000] def\r\n");
	CHECK(!kmsg_mid_line(&k));

	/* replaying: reads stop while the queue is nearly full */
	memset(&k, 0, sizeof(k));
	k.fd = 99;
	k.level = 7;
	CHECK(kmsg_want_read(&k));
	k.len = KMSG_QUEUE - 100;
	CHECK(!kmsg_want_read(&k));
	k.live = 1;
	CHECK(kmsg_want_read(&k));

	if (!fails)
		printf("ok    kmsg\n");
	return fails != 0;
}
