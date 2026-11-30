/* SPDX-License-Identifier: GPL-3.0-only */
/* Hardware-independent checks; golden CRCs are captured DLA-32 traffic,
 * expected samples are generated independently in the time domain. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <config.h>
#include <check.h>
#include "lib.h"
#include "../src/hardware/fnirsi-dla32/protocol.h"
#include "../src/hardware/fnirsi-dla32/drain-policy.h"
/* Exercise the non-WCH capability profile on every host. */
#define DLA_WCH_WORKER 0
#include "../src/hardware/fnirsi-dla32/capabilities.h"

#define CHECK(expr) ck_assert(expr)

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void golden_commands(void)
{
	uint8_t packet[2048], trigger[32] = {0};
	const uint8_t on[] = {0x0a,0x17,0x0b,0x00,0x10,0x40,0x4b,0x4c,0x00,0x14,0x00,0x00,0x00,0x0b,0x08,0xd7,0xee,0xc0};
	const uint8_t off[] = {0x0a,0x17,0x03,0x00,0x10,0x0b,0xe4,0x3e,0xc0,0x2d};
	const uint32_t samples[] = {50000,100000,250000,500000};
	const uint32_t crc[] = {0xbd356d1a,0x53da43d7,0xfd110ef8,0x73775bce};
	unsigned int i;
	struct dla_setup_config cfg = {0};

	for (i = 0; i < 4; i++) {
		dla_setup(packet,160,2,samples[i]);
		CHECK(get32(packet+41) == crc[i]);
		CHECK(get32(packet+32) == samples[i]);
	}
	dla_setup(packet,60,7,50000); CHECK(get32(packet+41)==0x5b5d739f);
	dla_setup(packet,250,1,50000); CHECK(get32(packet+41)==0x1256301f);
	cfg.samplerate=200000000; cfg.samplerate_index=11; cfg.threshold=160;
	cfg.threshold_range=2; cfg.interval_ms=3; cfg.duration_ms=1;
	cfg.samples=200000; cfg.buffer=1; cfg.trigger_position=10;
	dla_setup_configure(packet,&cfg); CHECK(get32(packet+41)==0x50401304);
	cfg.samplerate=1000000000; cfg.samplerate_index=14; cfg.samples=1000000;
	dla_setup_configure(packet,&cfg); CHECK(get32(packet+41)==0x5f257f20);
	cfg.samples=UINT64_C(10000000000); dla_setup_configure(packet,&cfg);
	CHECK(get32(packet+32)==UINT32_C(0x540be400)); CHECK(get32(packet+36)==2);
	dla_stop(packet); CHECK(get32(packet+13)==0xd724fce6);
	CHECK(dla_pwm(packet,0,5000000,20,1)==0); CHECK(!memcmp(packet+8,on,sizeof(on)));
	CHECK(dla_pwm(packet,0,0,0,0)==0); CHECK(!memcmp(packet+8,off,sizeof(off)));
	for (i=0;i<4;i++) { CHECK(dla_pwm(packet,i,1000,50,1)==0); CHECK(packet[12]==0x10+i); }
	CHECK(dla_pwm(packet,4,1000,50,1)<0);
	CHECK(dla_pwm(packet,0,0,50,1)<0); CHECK(dla_pwm(packet,0,20000001,50,1)<0);
	CHECK(dla_pwm(packet,0,1000,0,1)==0); CHECK(dla_pwm(packet,0,1000,100,1)==0);
	CHECK(dla_pwm(packet,0,1000,101,1)<0);
	trigger[31]=3; CHECK(dla_channels_config(packet,UINT32_C(0x80000001),trigger,0)==0);
	CHECK(get32(packet+13)==UINT32_C(0x80000001)); CHECK(packet[48]==3);
	CHECK(dla_channels_config(packet,0,trigger,0)<0);
	trigger[31]=6; CHECK(dla_channels_config(packet,UINT32_MAX,trigger,0)<0);
}

static void decode_case(uint32_t mask, unsigned int stream)
{
	struct dla_decoder decoder;
	uint8_t wire[64], decoded[64], actual[64], tail[32], pattern;
	uint32_t expected[16]={0}, value;
	unsigned int ch, lane=0, frame, t, b;
	size_t split, pending, first, second;
	CHECK(dla_decoder_init(&decoder,mask,stream)==0);
	memset(wire,0xff,sizeof(wire));
	for (ch=0;ch<32;ch++) {
		if (!(mask & (UINT32_C(1)<<ch))) continue;
		for (frame=0;frame<2;frame++) {
			pattern=(uint8_t)(0xa6U^(ch*29U+frame*83U));
			wire[frame*decoder.wire_channels+lane]=pattern;
			for (t=0;t<8;t++) if (pattern & (1U<<t)) expected[frame*8+t]|=UINT32_C(1)<<ch;
		}
		lane++;
	}
	memset(decoded,0xcc,sizeof(decoded));
	dla_decode_frames(&decoder,decoded,wire,2);
	for (t=0;t<16;t++) {
		value=0;
		for (b=0;b<decoder.unitsize;b++) value|=(uint32_t)decoded[t*decoder.unitsize+b]<<(b*8);
		CHECK(value==expected[t]);
	}
	for (split=0;split<=decoder.wire_channels*2;split++) {
		pending=first=second=0;
		CHECK(dla_decode_feed(&decoder,tail,&pending,actual,sizeof(actual),wire,split,&first)==0);
		CHECK(dla_decode_feed(&decoder,tail,&pending,actual+first,sizeof(actual)-first,wire+split,decoder.wire_channels*2-split,&second)==0);
		CHECK(pending==0); CHECK(first+second==16*decoder.unitsize);
		CHECK(!memcmp(actual,decoded,first+second));
	}
	pending=0;
	CHECK(dla_decode_feed(&decoder,tail,&pending,actual,0,wire,decoder.wire_channels,&first)<0);
	CHECK(pending==0);
}

START_TEST(test_protocol)
{
	const uint32_t masks[]={1,3,5,0x81,0x101,0x8000,0x10000,0x80000000,0x80000001,0x80010081,0xffffffff};
	struct dla_decoder decoder;
	unsigned int i, mode;
	uint32_t random=0x13579bdf;
	golden_commands();
	CHECK(dla_decoder_init(&decoder,0,0)<0);
	for (mode=0;mode<2;mode++) {
		for (i=0;i<32;i++) decode_case(UINT32_C(1)<<i,mode);
		for (i=0;i<sizeof(masks)/sizeof(masks[0]);i++) decode_case(masks[i],mode);
		for (i=0;i<256;i++) {
			random^=random<<13; random^=random>>17; random^=random<<5;
			decode_case(random,mode);
		}
	}
}
END_TEST

START_TEST(test_threshold_encoding)
{
	const int16_t presets[] = {250, 160, 150, 120, 90, 70, 60};
	const double invalid[] = {-5.01, 5.01, 0.005, NAN, INFINITY, -INFINITY};
	struct dla_setup_config cfg = {0};
	uint8_t packet[DLA_COMMAND_SIZE];
	int16_t value;
	int cv;
	unsigned int i;

	for (cv = -500; cv <= 500; cv++) {
		value = 1234;
		CHECK(dla_threshold_from_volts(cv / 100.0, cv / 100.0, &value) == 0);
		CHECK(value == cv);
		cfg.threshold = (uint16_t)value;
		cfg.threshold_range = dla_threshold_preset(value);
		dla_setup_configure(packet, &cfg);
		CHECK(packet[22] == ((uint16_t)cv & 0xff));
		CHECK(packet[23] == ((uint16_t)cv >> 8));
	}
	for (i = 0; i < ARRAY_SIZE(presets); i++)
		CHECK(dla_threshold_preset(presets[i]) == i + 1);
	CHECK(dla_threshold_preset(-500) == 0);
	CHECK(dla_threshold_preset(0) == 0);
	CHECK(dla_threshold_preset(500) == 0);
	for (i = 0; i < ARRAY_SIZE(invalid); i++) {
		value = 1234;
		CHECK(dla_threshold_from_volts(invalid[i], invalid[i], &value) < 0);
		CHECK(value == 1234);
	}
	CHECK(dla_threshold_from_volts(0.6, 1.6, &value) < 0);
	CHECK(dla_threshold_from_volts(0, 0, NULL) < 0);
	/* Independent signed custom vector: -5 V -> 0xfe0c, preset Custom. */
	cfg.threshold = 0xfe0c;
	cfg.threshold_range = 0;
	dla_setup_configure(packet, &cfg);
	CHECK(packet[22] == 0x0c && packet[23] == 0xfe && packet[24] == 0);
}
END_TEST

START_TEST(test_pwm_dc_endpoints)
{
	uint8_t packet[DLA_COMMAND_SIZE];
	unsigned int channel;

	for (channel = 0; channel < 4; channel++) {
		CHECK(dla_pwm(packet, channel, 1000000, 0, 1) == 0);
		CHECK(packet[12] == 0x10 + channel);
		CHECK(get32(packet + 13) == 1000000);
		CHECK(get32(packet + 17) == 0);
		CHECK(dla_pwm(packet, channel, 1000000, 100, 1) == 0);
		CHECK(get32(packet + 17) == 100);
	}
	/* Golden CRCs from an independent zlib framing fixture. */
	CHECK(dla_pwm(packet, 0, 1000000, 0, 1) == 0);
	CHECK(get32(packet + 22) == 0x03c12ad1);
	CHECK(dla_pwm(packet, 0, 1000000, 100, 1) == 0);
	CHECK(get32(packet + 22) == 0xb7854a85);
	CHECK(dla_pwm(packet, 0, 1000000, 101, 1) < 0);
	CHECK(dla_pwm(packet, 0, 20000001, 50, 1) < 0);
}
END_TEST

START_TEST(test_portable_controls)
{
	unsigned int i;
	uint32_t writable = SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST;
	gboolean ratio = FALSE, duration = FALSE, generator = FALSE, continuous = FALSE;

	for (i = 0; i < ARRAY_SIZE(logic_drvopts); i++)
		generator |= logic_drvopts[i] == SR_CONF_SIGNAL_GENERATOR;
	for (i = 0; i < ARRAY_SIZE(logic_devopts); i++) {
		ratio |= logic_devopts[i] == (SR_CONF_CAPTURE_RATIO | writable);
		duration |= logic_devopts[i] == (SR_CONF_LIMIT_MSEC | writable);
		continuous |= logic_devopts[i] == (SR_CONF_CONTINUOUS | SR_CONF_GET | SR_CONF_SET);
	}
	CHECK(generator);
	CHECK(ratio);
	CHECK(duration);
	CHECK(continuous);
}
END_TEST

struct drain_fixture {
	int counts[8], errors[8], reads;
};

static int fake_drain_read(void *opaque, uint8_t *buffer, int length, int *count)
{
	struct drain_fixture *f = opaque;
	(void)buffer;
	CHECK(f->reads < 8);
	*count = f->counts[f->reads];
	CHECK(length > 0);
	return f->errors[f->reads++];
}

static int64_t fake_drain_now(void *opaque)
{
	return ((struct drain_fixture *)opaque)->reads * 20;
}

START_TEST(test_stop_drain_outcomes)
{
	uint8_t buffer[32];
	struct dla_drain_result result;
	struct drain_fixture f = {{0, 8, 0, 0}, {0}, 0};
	/* An empty timeout followed by residual data is not a quiet endpoint. */
	CHECK(dla_drain_endpoint(&f, buffer, 32, 64, 200, 2,
		fake_drain_read, fake_drain_now, &result) == 0);
	CHECK(f.reads == 4 && result.bytes == 8 && result.empty_reads == 2);
	f = (struct drain_fixture){{0}, {0, -4}, 0};
	CHECK(dla_drain_endpoint(&f, buffer, 32, 64, 200, 2,
		fake_drain_read, fake_drain_now, &result) < 0);
	CHECK(result.read_error == -4 && result.empty_reads == 1);
	f = (struct drain_fixture){{32, 32}, {0}, 0};
	CHECK(dla_drain_endpoint(&f, buffer, 32, 64, 200, 2,
		fake_drain_read, fake_drain_now, &result) < 0);
	CHECK(f.reads == 2 && result.bytes == 64);
	f = (struct drain_fixture){{8, 8, 8}, {0}, 0};
	CHECK(dla_drain_endpoint(&f, buffer, 32, 64, 40, 2,
		fake_drain_read, fake_drain_now, &result) < 0);
	CHECK(f.reads == 2 && result.bytes == 16);
	f = (struct drain_fixture){{33}, {0}, 0};
	CHECK(dla_drain_endpoint(&f, buffer, 32, 64, 200, 2,
		fake_drain_read, fake_drain_now, &result) < 0);
	CHECK(result.read_error < 0 && result.bytes == 0);
}
END_TEST

Suite *suite_fnirsi_dla32(void)
{
	Suite *s;
	TCase *tc;

	s = suite_create("fnirsi-dla32");
	tc = tcase_create("protocol");
	tcase_add_test(tc, test_protocol);
	tcase_add_test(tc, test_threshold_encoding);
	tcase_add_test(tc, test_pwm_dc_endpoints);
	tcase_add_test(tc, test_portable_controls);
	tcase_add_test(tc, test_stop_drain_outcomes);
	suite_add_tcase(s, tc);
	return s;
}
