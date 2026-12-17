#include "config.h"
#include <assert.h>
#include <ccan/mem/mem.h>
#include <stdint.h>
#include <tests/fuzz/libfuzz.h>
#include <tests/fuzz/wire.h>
#include <wire/peer_wire.h>

struct splice_ack {
	struct channel_id channel_id;
	s64 relative_satoshis;
	struct pubkey funding_pubkey;
	struct tlv_splice_ack_tlvs *tlvs;
};

static void *encode(const tal_t *ctx, const struct splice_ack *s)
{
	return towire_splice_ack(ctx, &s->channel_id,
				 s->relative_satoshis, &s->funding_pubkey,
				 s->tlvs);
}

static struct splice_ack *decode(const tal_t *ctx, const void *p)
{
	struct splice_ack *s = tal(ctx, struct splice_ack);

	if (fromwire_splice_ack(s, p, &s->channel_id,
				&s->relative_satoshis, &s->funding_pubkey,
				&s->tlvs))
		return s;
	return tal_free(s);
}

static bool equal(const struct splice_ack *x, const struct splice_ack *y)
{
	size_t upto_tlvs = (uintptr_t)&x->tlvs - (uintptr_t)x;
	if (memcmp(x, y, upto_tlvs) != 0)
		return false;

	assert(x->tlvs && y->tlvs);
	if (!tal_arr_eq(x->tlvs->max_htlc_value_in_flight,
			y->tlvs->max_htlc_value_in_flight))
		return false;

	return !!x->tlvs->require_confirmed_inputs ==
	       !!y->tlvs->require_confirmed_inputs;
}

void run(const u8 *data, size_t size)
{
	test_decode_encode(data, size, WIRE_SPLICE_ACK, struct splice_ack);
}
