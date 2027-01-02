#ifndef LIGHTNING_LIGHTNINGD_CLOSING_CONTROL_H
#define LIGHTNING_LIGHTNINGD_CLOSING_CONTROL_H
#include "config.h"
#include <ccan/short_types/short_types.h>
#include <stdbool.h>

struct bitcoin_tx;
struct channel;
struct lightningd;
struct peer_fd;

/* Is this shaped like the commitment transactions we hand out? */
bool is_commitment_shaped(const struct bitcoin_tx *tx);

/* Sanity-check a close tx from a (simple)closing subdaemon before
 * we store and broadcast it: exactly one input spending our funding outpoint,
 * a closing-shaped tx (not a commitment), and every output to a known shutdown
 * script (or a zero-value OP_RETURN with option_simple_close).  Returns an
 * error string (child of @ctx), or NULL if it looks like a valid close. */
const char *close_tx_check(const tal_t *ctx,
			   const struct channel *channel,
			   const struct bitcoin_tx *tx);

/* Find cmd_id for closing command, if any. */
const char *cmd_id_from_close_command(const tal_t *ctx,
				      struct lightningd *ld, struct channel *channel);

/* Resolve a close command for a channel that will be closed soon. */
void resolve_close_command(struct lightningd *ld, struct channel *channel,
			   bool cooperative, const struct bitcoin_tx **close_txs);

void peer_start_closingd(struct channel *channel,
			 struct peer_fd *peer_fd);

/* Start a mutual close of a channel run by channeld (normal, awaiting lock-in
 * or awaiting a splice), as `close` would with no options (but without a
 * command, so no unilateral timeout).  False if it can't start one. */
bool channel_start_mutual_close(struct channel *channel, const char *why);

#endif /* LIGHTNING_LIGHTNINGD_CLOSING_CONTROL_H */
