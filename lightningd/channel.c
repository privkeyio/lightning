#include "config.h"
#include <ccan/tal/str/str.h>
#include <common/blockheight_states.h>
#include <common/clock_time.h>
#include <common/closing_fee.h>
#include <common/fee_states.h>
#include <common/json_command.h>
#include <common/randbytes.h>
#include <common/timeout.h>
#include <common/wire_error.h>
#include <hsmd/hsmd_wiregen.h>
#include <lightningd/channel.h>
#include <lightningd/channel_control.h>
#include <lightningd/channel_gossip.h>
#include <lightningd/channel_state_names_gen.h>
#include <lightningd/closed_channel.h>
#include <lightningd/connect_control.h>
#include <lightningd/hsm_control.h>
#include <lightningd/notification.h>
#include <lightningd/opening_common.h>
#include <lightningd/subd.h>
#include <wallet/txfilter.h>

void channel_set_owner(struct channel *channel, struct subd *owner)
{
	struct subd *old_owner = channel->owner;
	channel->owner = owner;

	if (old_owner)
		subd_release_channel(old_owner, channel);
}

struct htlc_out *channel_has_htlc_out(const struct channel *channel)
{
	struct htlc_out_map_iter outi;
	struct htlc_out *hout;
	struct lightningd *ld = channel->peer->ld;

	for (hout = htlc_out_map_first(ld->htlcs_out, &outi);
	     hout;
	     hout = htlc_out_map_next(ld->htlcs_out, &outi)) {
		if (hout->key.channel == channel)
			return hout;
	}

	return NULL;
}

struct htlc_in *channel_has_htlc_in(const struct channel *channel)
{
	struct htlc_in_map_iter ini;
	struct htlc_in *hin;
	struct lightningd *ld = channel->peer->ld;

	for (hin = htlc_in_map_first(ld->htlcs_in, &ini);
	     hin;
	     hin = htlc_in_map_next(ld->htlcs_in, &ini)) {
		if (hin->key.channel == channel)
			return hin;
	}

	return NULL;
}

static void destroy_channel(struct channel *channel)
{
	/* Must not have any HTLCs! */
	struct htlc_out *hout = channel_has_htlc_out(channel);
	struct htlc_in *hin = channel_has_htlc_in(channel);

	if (hout)
		fatal("Freeing channel %s has hout %s",
		      channel_state_name(channel),
		      htlc_state_name(hout->hstate));

	if (hin)
		fatal("Freeing channel %s has hin %s",
		      channel_state_name(channel),
		      htlc_state_name(hin->hstate));

	for (size_t i = 0; i < tal_count(channel->forgets); i++)
		was_pending(command_fail(channel->forgets[i], LIGHTNINGD,
			    "Channel structure was freed!"));

	/* Free any old owner still hanging around. */
	channel_set_owner(channel, NULL);

	list_del_from(&channel->peer->channels, &channel->list);
}

void delete_channel(struct channel *channel STEALS,
		    bool completely_eliminate)
{
	const u8 *msg;
	struct peer *peer = channel->peer;
	struct lightningd *ld = peer->ld;

	if (channel->dbid != 0) {
		/* We no longer care about the funding transaction */
		channel_unwatch_funding(ld, channel);

		wallet_channel_close(ld->wallet, channel);
		/* Never open at all, not ours. */
		if (completely_eliminate)
			wallet_channel_delete(ld->wallet, channel);
		else {
			wallet_load_one_closed_channel(ld->wallet, ld->closed_channels, channel->dbid);
			/* Nothing can spend the funding output any more, so
			 * no revoked commitment can turn up: keep only the
			 * last secret, which channel_reestablish still
			 * needs. */
			if (channel->their_secrets_in_db
			    && channel->their_secrets_received > 1)
				independent_secrets_prune(ld, channel->dbid,
							  channel->their_secrets_received - 1);
		}
	}

	/* Tell the hsm to forget the channel, needs to be after it's
	 * been forgotten here */
	if (hsm_capable(ld, WIRE_HSMD_FORGET_CHANNEL)) {
		msg = towire_hsmd_forget_channel(NULL, &peer->id, channel->dbid);
		msg = hsm_sync_req(tmpctx, ld, take(msg));
		if (!fromwire_hsmd_forget_channel_reply(msg))
			fatal("HSM gave bad hsm_forget_channel_reply %s", tal_hex(msg, msg));
	}

	notify_channel_state_changed(channel->peer->ld,
				     &channel->peer->id,
				     &channel->cid,
				     channel->scid,
				     clock_time(),
				     channel->state,
				     CLOSED,
				     REASON_UNKNOWN,
				     NULL);

	/* forget() and the like: the command must not outlive the channel */
	channel_fail_splice_command(channel, "Channel deleted", false);
	tal_free(channel);

	maybe_delete_peer(peer);
}

bool maybe_cleanup_last_inflight(struct channel *channel)
{
	struct channel_inflight *inflight;
	inflight = channel_current_inflight(channel);
	if (!inflight)
		return false;

	if (inflight->last_tx)
		return false;

	/* Don't drop an inflight we already signed (BOLT #2 tx_abort
	 * receiver rule). */
	if (inflight->i_sent_sigs)
		return false;

	/* Remove from database */
	wallet_channel_inflight_cleanup_incomplete(
			channel->peer->ld->wallet, channel->dbid);
	tal_free(inflight);
	return true;
}

void get_channel_basepoints(struct lightningd *ld,
			    const struct node_id *peer_id,
			    const u64 dbid,
			    struct basepoints *local_basepoints,
			    struct pubkey *local_funding_pubkey)
{
	const u8 *msg;

	assert(dbid != 0);
	msg = towire_hsmd_get_channel_basepoints(NULL, peer_id, dbid);
	msg = hsm_sync_req(tmpctx, ld, take(msg));
	if (!fromwire_hsmd_get_channel_basepoints_reply(msg, local_basepoints,
						       local_funding_pubkey))
		fatal("HSM gave bad hsm_get_channel_basepoints_reply %s",
		      tal_hex(msg, msg));
}

static void destroy_inflight(struct channel_inflight *inflight)
{
	list_del_from(&inflight->channel->inflights, &inflight->list);
}

struct channel_inflight *
new_inflight(struct channel *channel,
	     struct pubkey *remote_funding,
	     const struct bitcoin_outpoint *funding_outpoint,
	     u32 funding_feerate,
	     struct amount_sat total_funds,
	     struct amount_sat our_funds,
	     struct wally_psbt *psbt STEALS,
	     const u32 lease_expiry,
	     const secp256k1_ecdsa_signature *lease_commit_sig,
	     const u32 lease_chan_max_msat, const u16 lease_chan_max_ppt,
	     const u32 lease_blockheight_start,
	     const struct amount_msat lease_fee,
	     const struct amount_sat lease_amt,
	     s64 splice_amnt,
	     bool i_am_initiator,
	     bool force_sign_first,
	     bool i_sent_sigs)
{
	struct channel_inflight *inflight
		= tal(channel, struct channel_inflight);
	struct funding_info *funding
		= tal(inflight, struct funding_info);

	funding->outpoint = *funding_outpoint;
	funding->total_funds = total_funds;
	funding->feerate = funding_feerate;
	funding->our_funds = our_funds;
	funding->splice_amnt = splice_amnt;
	funding->splice_remote_funding = tal_steal(funding, remote_funding);

	inflight->funding = funding;
	inflight->channel = channel;
	inflight->remote_tx_sigs = false;
	inflight->funding_psbt = tal_steal(inflight, psbt);
	inflight->last_tx = NULL;
	inflight->tx_broadcast = false;
	inflight->scid = NULL;

	/* Channel lease infos */
	inflight->lease_blockheight_start = lease_blockheight_start;
	inflight->lease_expiry = lease_expiry;
	inflight->lease_commit_sig
		= tal_dup_or_null(inflight, secp256k1_ecdsa_signature,
				  lease_commit_sig);

	inflight->lease_chan_max_msat = lease_chan_max_msat;
	inflight->lease_chan_max_ppt = lease_chan_max_ppt;
	inflight->lease_fee = lease_fee;
	inflight->lease_amt = lease_amt;

	inflight->i_am_initiator = i_am_initiator;
	inflight->force_sign_first = force_sign_first;
	inflight->locked_scid = NULL;
	inflight->i_sent_sigs = i_sent_sigs;
	inflight->splice_locked_memonly = false;

	list_add_tail(&channel->inflights, &inflight->list);
	tal_add_destructor(inflight, destroy_inflight);

	return inflight;
}

void inflight_set_last_tx(struct channel_inflight *inflight,
		          struct bitcoin_tx *last_tx,
		          const struct bitcoin_signature last_sig)
{
	assert(inflight->last_tx == NULL);
	assert(last_tx);

	inflight->last_tx = bitcoin_tx_with_psbt(inflight, last_tx->psbt);
	inflight->last_sig = last_sig;
}

struct open_attempt *new_channel_open_attempt(struct channel *channel)
{
	struct open_attempt *oa = tal(channel, struct open_attempt);
	oa->channel = channel;
	/* Copy over the config; we'll clobber the reserve */
	oa->our_config = channel->our_config;
	oa->role = channel->opener == LOCAL ? TX_INITIATOR : TX_ACCEPTER;
	oa->our_upfront_shutdown_script = NULL;
	oa->cmd = NULL;
	oa->aborted = false;
	oa->open_msg = NULL;

	return oa;
}

struct channel_type *desired_channel_type(const tal_t *ctx,
					  const struct feature_set *our_features,
					  const u8 *their_features)
{
	struct channel_type *type;
	if (feature_negotiated(our_features, their_features,
			       OPT_ANCHORS_ZERO_FEE_HTLC_TX))
		type = channel_type_anchors_zero_fee_htlc(ctx);
	else
		type = channel_type_static_remotekey(ctx);
	if (feature_offered(our_features->bits[INIT_FEATURE], OPT_UNIFIED_SIGS))
		set_feature_bit(&type->features, OPT_UNIFIED_SIGS);
	/* Unlike the unified signer, this one is only for peers which have
	 * it too: everyone else gets the usual shachain channel. */
	if (feature_negotiated(our_features, their_features,
			       OPT_INDEPENDENT_SECRETS))
		channel_type_set_independent_secrets(type);
	return type;
}

/* We add it to a type the caller named whenever both of us have it, but
 * BOLT 2 says the opener SHOULD NOT set a type containing a feature which
 * was not negotiated. */
const char *independent_secrets_unnegotiated(const struct lightningd *ld,
					     const struct peer *peer,
					     const struct channel_type *ctype)
{
	if (ld->dev_any_channel_type
	    || !channel_type_has(ctype, OPT_INDEPENDENT_SECRETS)
	    || feature_negotiated(ld->our_features, peer->their_features,
				  OPT_INDEPENDENT_SECRETS))
		return NULL;
	return "channel_type has option_independent_secrets, which the peer"
		" doesn't offer";
}

/* The fork's BOLT 3 (lightning-blake2b/bolts#17) says that a node whose
 * per-commitment secrets don't come from the seed MUST include
 * option_independent_secrets in the channel_type it proposes, and MUST NOT
 * accept a channel whose channel_type doesn't include it. */
const char *dev_independent_secrets_refused(const struct lightningd *ld,
					    const struct channel_type *ctype)
{
	if (!ld->dev_hsmd_independent_secrets_sender
	    || ld->dev_independent_secrets_any_channel
	    || feature_offered(ctype->features, OPT_INDEPENDENT_SECRETS))
		return NULL;
	return "With --dev-independent-secrets-sender our per-commitment"
		" secrets don't come from a shachain, so a channel needs"
		" option_independent_secrets";
}

/* Does @c count against max_independent_secrets_channels: a channel with
 * option_independent_secrets which the peer opened, from when we accept its
 * offer until its secrets are gone? */
static bool independent_secrets_counted(const struct channel *c)
{
	if (c->opener != REMOTE)
		return false;
	/* Still being opened: from when we accepted the offer. */
	if (c->dbid == 0)
		return c->independent_secrets_offer;
	if (!c->type || !channel_has(c, OPT_INDEPENDENT_SECRETS))
		return false;
	/* A closed channel keeps the secrets it stored until it is
	 * irrevocably resolved (wallet_channel_close), and then leaves
	 * peer->channels.  One which stored none costs nothing. */
	return !channel_state_closed(c->state) || c->their_secrets_in_db;
}

/* How many channels from @peer count, but not @opening (the one being
 * checked, whether in peer->channels or the uncommitted v1 open). */
static u32 independent_secrets_peer_count(const struct peer *peer,
					  const struct channel *opening)
{
	const struct channel *c;
	u32 num = 0;

	list_for_each(&peer->channels, c, list) {
		if (c != opening && independent_secrets_counted(c))
			num++;
	}
	/* A v1 open in flight, from when we accepted its offer. */
	if (peer->uncommitted_channel
	    && peer->uncommitted_channel->independent_secrets)
		num++;
	return num;
}

/* Does @c count against max_independent_secrets_channels_total?  Only once
 * it has cost its opener something: its funding is confirmed (it has a
 * short_channel_id), or it stores secrets.  Otherwise throwaway node ids
 * could hold every place with opens they never fund. */
static bool independent_secrets_total_counted(const struct channel *c)
{
	return c->dbid != 0
		&& independent_secrets_counted(c)
		&& (c->their_secrets_in_db || c->scid);
}

/* How many channels, from all peers, count against
 * max_independent_secrets_channels_total when we're offered another. */
static u32 independent_secrets_total_count(const struct lightningd *ld)
{
	const struct peer *p;
	const struct channel *c;
	struct peer_node_id_map_iter it;
	u32 num = 0;

	for (p = peer_node_id_map_first(ld->peers, &it);
	     p;
	     p = peer_node_id_map_next(ld->peers, &it)) {
		list_for_each(&p->channels, c, list) {
			if (independent_secrets_total_counted(c))
				num++;
		}
	}
	return num;
}

/* lightning-blake2b/bolts#17, BOLT 3:
 *  - if both peers set `option_independent_secrets`:
 *...
 *    - MAY refuse such a channel by its own policy, for example from a peer
 *      that already has many such channels with it.
 *
 * Each such channel can make us store up to about 1.2 times
 * max_independent_secrets secrets, so this bounds what one peer costs, and
 * max_independent_secrets_channels_total what all of them do: node ids cost
 * nothing.  The total counts only channels which have cost their opener
 * something, so opens in flight at the same time are each accepted, and can
 * confirm together: so channel_add_their_secret() counts again when one
 * first stores secrets. */
const char *independent_secrets_peer_refused(const struct lightningd *ld,
					     const struct peer *peer,
					     const struct channel *opening,
					     const struct channel_type *ctype)
{
	if (!channel_type_has(ctype, OPT_INDEPENDENT_SECRETS))
		return NULL;

	if (ld->max_independent_secrets_channels != 0
	    && independent_secrets_peer_count(peer, opening)
	       >= ld->max_independent_secrets_channels)
		return tal_fmt(tmpctx, "Too many channels with"
			       " option_independent_secrets which you opened,"
			       " counting those still opening and those whose"
			       " secrets we still store: we accept at most %u",
			       ld->max_independent_secrets_channels);

	if (ld->max_independent_secrets_channels_total != 0
	    && independent_secrets_total_count(ld)
	       >= ld->max_independent_secrets_channels_total)
		return tal_fmt(tmpctx, "Too many channels with"
			       " option_independent_secrets opened to"
			       " us, counting those whose funding is"
			       " confirmed and those whose secrets we"
			       " store: we accept at most %u",
			       ld->max_independent_secrets_channels_total);
	return NULL;
}

u64 channel_their_revocations(const struct channel *channel)
{
	if (channel->their_secrets_in_db)
		return channel->their_secrets_received;
	return revocations_received(&channel->their_shachain.chain);
}

u64 channel_their_stored_secrets(const struct channel *channel)
{
	if (!channel->their_secrets_in_db)
		return 0;
	/* The shachain stopped taking them at the first which didn't fit,
	 * and the db has every one from there on, without gaps. */
	return channel->their_secrets_received
		- revocations_received(&channel->their_shachain.chain);
}

bool channel_their_last_secret(const struct channel *channel,
			       struct secret *secret)
{
	u64 num = channel_their_revocations(channel);

	/* BOLT #2:
	 *     - if `next_revocation_number` equals 0:
	 *       - MUST set `your_last_per_commitment_secret` to all zeroes
	 *     - otherwise:
	 *       - MUST set `your_last_per_commitment_secret` to the last
	 *         `per_commitment_secret` it received
	 */
	if (num == 0) {
		memset(secret, 0, sizeof(*secret));
		return true;
	}
	if (channel->their_secrets_in_db) {
		*secret = channel->their_last_secret;
		return true;
	}
	return shachain_get_secret(&channel->their_shachain.chain, num - 1,
				   secret);
}

/* How many channels other than @channel, from all peers, store their peer's
 * secrets and count against max_independent_secrets_channels_total, leaving
 * out those already over it. */
static u32 independent_secrets_storing_others(const struct channel *channel)
{
	const struct lightningd *ld = channel->peer->ld;
	const struct peer *p;
	const struct channel *c;
	struct peer_node_id_map_iter it;
	u32 num = 0;

	for (p = peer_node_id_map_first(ld->peers, &it);
	     p;
	     p = peer_node_id_map_next(ld->peers, &it)) {
		list_for_each(&p->channels, c, list) {
			if (c != channel
			    && independent_secrets_counted(c)
			    && c->their_secrets_in_db
			    && !c->independent_secrets_over_total)
				num++;
		}
	}
	return num;
}

bool independent_secrets_total_full(const struct channel *channel)
{
	const struct lightningd *ld = channel->peer->ld;

	return ld->max_independent_secrets_channels_total != 0
		&& independent_secrets_storing_others(channel)
		   >= ld->max_independent_secrets_channels_total;
}

/* Opens accepted while other channels' funding wasn't confirmed can confirm
 * together, past max_independent_secrets_channels_total (see
 * independent_secrets_peer_refused).  What costs us is storing their
 * secrets, so when @channel first does, we count the other channels which
 * store theirs: if they fill the total, we close it as at
 * max_independent_secrets (see independent_secrets_cap).  Channels that are
 * only confirmed don't count here, so idle ones can't push out a peer that
 * uses its channel; nor do channels already over the total, so only the
 * extra ones close.  Those store another 10% of the limit at most. */
static void independent_secrets_check_total(struct channel *channel)
{
	struct lightningd *ld = channel->peer->ld;
	u32 others;

	if (!independent_secrets_counted(channel)
	    || ld->max_independent_secrets_channels_total == 0)
		return;

	others = independent_secrets_storing_others(channel);
	if (others < ld->max_independent_secrets_channels_total)
		return;

	log_unusual(channel->log,
		    "Storing the peer's secrets, while %u other channels"
		    " store theirs, filling"
		    " max-independent-secrets-channels-total=%u:"
		    " we will close this one",
		    others, ld->max_independent_secrets_channels_total);
	channel->independent_secrets_over_total = true;
	wallet_independent_secrets_over_total_set(ld->wallet, channel->dbid,
						  true);
}

bool channel_add_their_secret(struct channel *channel, u64 revokenum,
			      const struct secret *secret)
{
	struct wallet *w = channel->peer->ld->wallet;

	/* The shachain takes it if it is consistent with the secrets before
	 * it, as it always is from a peer which uses one. */
	if (!channel->their_secrets_in_db
	    && wallet_shachain_add_hash(w, &channel->their_shachain,
					shachain_index(revokenum), secret))
		return true;

	if (!channel_has(channel, OPT_INDEPENDENT_SECRETS))
		return false;

	/* lightning-blake2b/bolts#17, BOLT 3:
	 *   - MAY store per-commitment secrets in the compact representation of
	 *     [Efficient Per-commitment Secret Storage](#efficient-per-commitment-secret-storage),
	 *     for as long as each one it receives can be inserted into it:
	 *     - otherwise, MUST store that secret, and every later one,
	 *       individually, together with the number of the commitment
	 *       transaction it revokes.
	 */
	if (!channel->their_secrets_in_db) {
		log_info(channel->log,
			 "Per-commitment secret %"PRIu64" doesn't fit"
			 " a shachain: storing it, and every later one,"
			 " individually", revokenum);
		independent_secrets_check_total(channel);
	}
	/* The same db transaction as the rest of the revocation. */
	wallet_revocation_secret_add(w, channel->dbid, revokenum, secret);
	channel->their_secrets_in_db = true;
	channel->their_secrets_received = revokenum + 1;
	channel->their_last_secret = *secret;
	return true;
}

bool channel_their_secret_in_db(const struct channel *channel, u64 commitnum)
{
	/* The shachain holds them up to the first which didn't fit, and the
	 * db every one from there on, without gaps. */
	return channel->their_secrets_in_db
		&& commitnum >= revocations_received(&channel->their_shachain.chain)
		&& commitnum < channel->their_secrets_received;
}

bool channel_their_secret(const struct channel *channel, u64 commitnum,
			  struct secret *secret)
{
	if (commitnum < revocations_received(&channel->their_shachain.chain))
		return shachain_get_secret(&channel->their_shachain.chain,
					   commitnum, secret);
	if (!channel_their_secret_in_db(channel, commitnum))
		return false;
	return wallet_revocation_secret_get(channel->peer->ld->wallet,
					    channel->dbid, commitnum, secret);
}

/* A closed channel whose stored secrets we are deleting, but the last. */
struct independent_secrets_prune {
	u64 dbid;
	u64 keep;
};

/* A channel can store over a million secrets, and deleting them all in one
 * statement could hold up lightningd and the db for a while, so we delete a
 * batch at a time, each in its own transaction. */
static void independent_secrets_prune_batch(struct lightningd *ld)
{
	struct independent_secrets_prune p = ld->independent_secrets_prunes[0];
	u64 deleted;

	ld->independent_secrets_prune_timer = NULL;
	if (!wallet_revocation_secrets_prune(ld->wallet, p.dbid, p.keep,
					     ld->dev_independent_secrets_prune_batch,
					     &deleted))
		tal_arr_remove(&ld->independent_secrets_prunes, 0);
	if (deleted)
		log_debug(ld->log, "Pruned %"PRIu64" stored per-commitment"
			  " secrets of closed channel %"PRIu64,
			  deleted, p.dbid);

	if (tal_count(ld->independent_secrets_prunes) != 0)
		ld->independent_secrets_prune_timer
			= new_reltimer(ld->timers, ld, time_from_msec(10),
				       independent_secrets_prune_batch, ld);
}

void independent_secrets_prune(struct lightningd *ld, u64 dbid, u64 keep)
{
	struct independent_secrets_prune p = { .dbid = dbid, .keep = keep };

	if (!ld->independent_secrets_prunes)
		ld->independent_secrets_prunes
			= tal_arr(ld, struct independent_secrets_prune, 0);
	tal_arr_expand(&ld->independent_secrets_prunes, p);
	if (!ld->independent_secrets_prune_timer)
		ld->independent_secrets_prune_timer
			= new_reltimer(ld->timers, ld, time_from_sec(0),
				       independent_secrets_prune_batch, ld);
}

void independent_secrets_prune_closed(struct lightningd *ld)
{
	struct closed_channel_map_iter it;
	struct closed_channel *cc;
	u64 deleted;

	for (cc = closed_channel_map_first(ld->closed_channels, &it);
	     cc;
	     cc = closed_channel_map_next(ld->closed_channels, &it)) {
		if (!cc->their_secrets_in_db || cc->their_secrets_received < 2)
			continue;
		/* Only if a restart interrupted its pruning (a max of 0
		 * deletes none, just tells us). */
		if (wallet_revocation_secrets_prune(ld->wallet, cc->dbid,
						    cc->their_secrets_received - 1,
						    0, &deleted))
			independent_secrets_prune(ld, cc->dbid,
						  cc->their_secrets_received - 1);
	}
}

static void chanmap_remove(struct lightningd *ld,
			   const struct channel *channel,
			   struct short_channel_id scid)
{
	struct scid_to_channel *scc = channel_scid_map_get(ld->channels_by_scid, scid);
	assert(scc->channel == channel);
	tal_free(scc);
}

static void destroy_scid_to_channel(struct scid_to_channel *scc,
				    struct lightningd *ld)
{
	if (!channel_scid_map_del(ld->channels_by_scid, scc))
		abort();
}

static void chanmap_add(struct lightningd *ld,
			struct channel *channel,
			struct short_channel_id scid)
{
	struct scid_to_channel *scc = tal(channel, struct scid_to_channel);
	scc->channel = channel;
	scc->scid = scid;
	channel_scid_map_add(ld->channels_by_scid, scc);
	tal_add_destructor2(scc, destroy_scid_to_channel, ld);
}

void channel_set_scid(struct channel *channel, const struct short_channel_id *new_scid)
{
	struct lightningd *ld = channel->peer->ld;

	/* Get rid of old one (if any) */
	if (channel->scid != NULL) {
		chanmap_remove(ld, channel, *channel->scid);
		channel->scid = tal_free(channel->scid);
	}

	/* Add new one (if any) */
	if (new_scid) {
		channel->scid = tal_dup(channel, struct short_channel_id, new_scid);
		chanmap_add(ld, channel, *new_scid);
	}
}

void channel_add_old_scid(struct channel *channel,
			  struct short_channel_id old_scid)
{
	/* If this is not public, we skip */
	if (!(channel->channel_flags & CHANNEL_FLAGS_ANNOUNCE_CHANNEL))
		return;

	if (!channel->old_scids)
		channel->old_scids = tal_dup(channel, struct short_channel_id, &old_scid);
	else
		tal_arr_expand(&channel->old_scids, old_scid);

	chanmap_add(channel->peer->ld, channel, old_scid);
}

static void remove_from_dbid_map(struct channel *channel)
{
	if (!channel_dbid_map_del(channel->peer->ld->channels_by_dbid, channel))
		abort();
}

void add_channel_to_dbid_map(struct lightningd *ld,
			     struct channel *channel)
{
	assert(channel->dbid != 0);
	channel_dbid_map_add(ld->channels_by_dbid, channel);
	tal_add_destructor(channel, remove_from_dbid_map);
}

struct channel *new_unsaved_channel(struct peer *peer,
				    u32 feerate_base,
				    u32 feerate_ppm)
{
	struct lightningd *ld = peer->ld;
	struct channel *channel = tal(ld, struct channel);
	const u8 *msg;

	channel->peer = peer;
	/* Not saved to the database yet! */
	channel->unsaved_dbid = wallet_get_channel_dbid(ld->wallet);
	/* A zero value database id means it's not saved in the database yet */
	channel->dbid = 0;
	channel->error = NULL;
	channel->openchannel_signed_cmd = NULL;
	channel->state = DUALOPEND_OPEN_INIT;
	channel->owner = NULL;
	channel->reestablished = false;
	memset(&channel->billboard, 0, sizeof(channel->billboard));
	/* Not known until the funding is negotiated, but
	 * find_channel_by_funding_outpoint() compares every channel's. */
	memset(&channel->funding, 0, sizeof(channel->funding));
	channel->billboard.transient = tal_fmt(channel, "%s",
					       "Empty channel init'd");
	channel->log = new_logger(channel, ld->log_book,
				  &peer->id,
				  "chan#%"PRIu64,
				  channel->unsaved_dbid);

	channel->our_config.id = 0;
	channel->open_attempt = NULL;

	channel->last_htlc_sigs = NULL;
	channel->remote_channel_ready = false;
	channel->scid = NULL;
	channel->old_scids = NULL;
	channel->next_index[LOCAL] = 1;
	channel->next_index[REMOTE] = 1;
	channel->next_htlc_id = 0;
	channel->next_their_htlc_id = 0;
	channel->funding_spend_watch = NULL;
	channel->inflight_spend_watches = NULL;
	/* FIXME: remove push when v1 deprecated */
	channel->push = AMOUNT_MSAT(0);
	channel->closing_fee_negotiation_step = 50;
	channel->closing_fee_negotiation_step_unit
		= CLOSING_FEE_NEGOTIATION_STEP_UNIT_PERCENTAGE;
	channel->shutdown_wrong_funding = NULL;
	channel->closing_feerate_range = NULL;
	channel->alias[REMOTE] = NULL;
	channel->alias[LOCAL] = tal(channel, struct short_channel_id);
	*channel->alias[LOCAL] = random_scid();
	/* We don't check for uniqueness.  We would crash on a clash, but your machine is
	 * probably broken beyond repair if it gets two equal 64 bit numbers */
	chanmap_add(channel->peer->ld, channel, *channel->alias[LOCAL]);

	channel->shutdown_scriptpubkey[REMOTE] = NULL;
	channel->last_was_revoke = false;
	channel->last_sent_commit = NULL;

	channel->feerate_base = feerate_base;
	channel->feerate_ppm = feerate_ppm;
	channel->old_feerate_timeout.ts.tv_sec = 0;
	channel->old_feerate_timeout.ts.tv_nsec = 0;
	/* closer not yet known */
	channel->closer = NUM_SIDES;
	channel->close_attempt_height = 0;
	channel->close_blockheight = NULL;
	/* In case someone looks at channels before open negotiation,
	 * initialize this with default */
	channel->type = desired_channel_type(channel,
					     ld->our_features,
					     peer->their_features);

	channel->static_remotekey_start[LOCAL]
		= channel->static_remotekey_start[REMOTE] = 0;

	channel->has_future_per_commitment_point = false;

	channel->lease_commit_sig = NULL;
	channel->ignore_fee_limits = ld->config.ignore_fee_limits;
	channel->last_stable_connection = 0;
	channel->stable_conn_timer = NULL;
	channel->onchaind_replay_watches = NULL;
	channel->pre_splice_reserves = NULL;
	channel->earlier_reserves = NULL;
	channel->earlier_reserves_floor = false;
	channel->onchaind_replay_blkid = NULL;
	/* Nothing happened yet */
	memset(&channel->stats, 0, sizeof(channel->stats));
	channel->state_changes = tal_arr(channel, struct channel_state_change *, 0);

	/* No shachain yet */
	channel->their_shachain.id = 0;
	shachain_init(&channel->their_shachain.chain);
	channel->their_secrets_in_db = false;
	channel->their_secrets_received = 0;
	channel->independent_secrets_offer = false;
	channel->independent_secrets_warned = false;
	channel->independent_secrets_lease_logged = false;
	channel->independent_secrets_splice_logged = false;
	channel->independent_secrets_close_tried = false;
	channel->independent_secrets_close_at = 0;
	channel->independent_secrets_close_started = 0;
	channel->independent_secrets_over_total = false;
	channel->independent_secrets_close_timer = NULL;
	memset(&channel->their_last_secret, 0,
	       sizeof(channel->their_last_secret));

	msg = towire_hsmd_new_channel(NULL, &peer->id, channel->unsaved_dbid);
	msg = hsm_sync_req(tmpctx, ld, take(msg));
	if (!fromwire_hsmd_new_channel_reply(msg))
		fatal("HSM gave bad hsm_new_channel_reply %s",
		      tal_hex(msg, msg));

	get_channel_basepoints(ld, &peer->id, channel->unsaved_dbid,
			       &channel->local_basepoints,
			       &channel->local_funding_pubkey);

	/* channel->channel_gossip gets populated once we know if it's public. */
	channel->channel_gossip = NULL;
	channel->forgets = tal_arr(channel, struct command *, 0);
	channel->funding_psbt = NULL;
	channel->withheld = false;
	list_add_tail(&peer->channels, &channel->list);
	channel->rr_number = peer->ld->rr_counter++;
	tal_add_destructor(channel, destroy_channel);

	list_head_init(&channel->inflights);
	return channel;
}

/*
 * The maximum msat that this node could possibly accept for an htlc.
 * It's the default htlc_maximum_msat in channel_updates, if none is
 * explicitly set (and the cap on what can be set!).
 *
 * We advertize the maximum value possible, defined as the smaller
 * of the remote's maximum in-flight HTLC or the total channel
 * capacity the reserve we have to keep.
 * FIXME: does this need fuzz?
 */
struct amount_msat htlc_max_possible_send(const struct channel *channel)
{
	struct amount_sat lower_bound;
	struct amount_msat lower_bound_msat;

	/* These shouldn't fail */
	if (!amount_sat_sub(&lower_bound, channel->funding_sats,
			    channel->channel_info.their_config.channel_reserve)) {
		log_broken(channel->log, "%s: their reserve %s > funding %s!",
			   __func__,
			   fmt_amount_sat(tmpctx, channel->funding_sats),
			   fmt_amount_sat(tmpctx,
					  channel->channel_info.their_config.channel_reserve));
		return AMOUNT_MSAT(0);
	}

	if (!amount_sat_to_msat(&lower_bound_msat, lower_bound)) {
		log_broken(channel->log, "%s: impossible size channel %s!",
			   __func__,
			   fmt_amount_sat(tmpctx, lower_bound));
		return AMOUNT_MSAT(0);
	}

	if (amount_msat_less(channel->channel_info.their_config.max_htlc_value_in_flight,
			     lower_bound_msat))
		lower_bound_msat = channel->channel_info.their_config.max_htlc_value_in_flight;

	return lower_bound_msat;
}

struct channel *new_channel(struct peer *peer, u64 dbid,
			    /* NULL or stolen */
			    struct wallet_shachain *their_shachain,
			    enum channel_state state,
			    enum side opener,
			    /* NULL or stolen */
			    struct logger *log,
			    const char *transient_billboard TAKES,
			    u8 channel_flags,
			    bool req_confirmed_ins_local,
			    bool req_confirmed_ins_remote,
			    const struct channel_config *our_config,
			    u32 minimum_depth,
			    u64 next_index_local,
			    u64 next_index_remote,
			    u64 next_htlc_id,
			    const struct bitcoin_outpoint *funding,
			    struct amount_sat funding_sats,
			    struct amount_msat push,
			    struct amount_sat our_funds,
			    bool remote_channel_ready,
			    /* NULL or stolen */
			    struct short_channel_id *scid TAKES,
			    struct short_channel_id *old_scids TAKES,
			    struct short_channel_id alias_local,
			    struct short_channel_id *alias_remote STEALS,
			    struct channel_id *cid,
			    struct amount_msat our_msat,
			    struct amount_msat msat_to_us_min,
			    struct amount_msat msat_to_us_max,
			    /* Stolen */
			    struct bitcoin_tx *last_tx,
			    const struct bitcoin_signature *last_sig,
			    /* NULL or stolen */
			    const struct bitcoin_signature *last_htlc_sigs,
			    const struct channel_info *channel_info,
			    const struct fee_states *fee_states TAKES,
			    /* NULL or stolen */
			    u8 *remote_shutdown_scriptpubkey,
			    const u8 *local_shutdown_scriptpubkey,
			    u64 final_key_idx,
			    bool last_was_revoke,
			    /* NULL or stolen */
			    struct changed_htlc *last_sent_commit,
			    u32 first_blocknum,
			    u32 min_possible_feerate,
			    u32 max_possible_feerate,
			    const struct basepoints *local_basepoints,
			    const struct pubkey *local_funding_pubkey,
			    bool has_future_per_commitment_point,
			    u32 feerate_base,
			    u32 feerate_ppm,
			    const u8 *remote_upfront_shutdown_script,
			    u64 local_static_remotekey_start,
			    u64 remote_static_remotekey_start,
			    const struct channel_type *type STEALS,
			    enum side closer,
			    u32 close_attempt_height,
			    enum state_change reason,
			    /* NULL or stolen */
			    const struct bitcoin_outpoint *shutdown_wrong_funding,
			    const struct height_states *height_states TAKES,
			    u32 lease_expiry,
			    secp256k1_ecdsa_signature *lease_commit_sig STEALS,
			    u32 lease_chan_max_msat,
			    u16 lease_chan_max_ppt,
			    struct amount_msat htlc_minimum_msat,
			    struct amount_msat htlc_maximum_msat,
			    bool ignore_fee_limits,
			    /* NULL or stolen */
			    struct peer_update *peer_update STEALS,
			    u64 last_stable_connection,
			    const struct channel_stats *stats,
			    struct channel_state_change **state_changes STEALS,
			    const struct wally_psbt *funding_psbt STEALS,
			    bool withheld)
{
	struct channel *channel = tal(peer->ld, struct channel);
	struct amount_msat htlc_min, htlc_max;

	bool anysegwit = !chainparams->is_elements && feature_negotiated(peer->ld->our_features,
                        peer->their_features,
                        OPT_SHUTDOWN_ANYSEGWIT);

	assert(dbid != 0);
	channel->peer = peer;
	channel->dbid = dbid;
	channel->unsaved_dbid = 0;
	channel->reestablished = false;
	channel->error = NULL;
	channel->open_attempt = NULL;
	channel->openchannel_signed_cmd = NULL;
	if (their_shachain)
		channel->their_shachain = *their_shachain;
	else {
		channel->their_shachain.id = 0;
		shachain_init(&channel->their_shachain.chain);
	}
	/* The wallet fills these in if the peer's secrets outgrew the
	 * shachain (option_independent_secrets). */
	channel->their_secrets_in_db = false;
	channel->their_secrets_received = 0;
	channel->independent_secrets_offer = false;
	channel->independent_secrets_warned = false;
	channel->independent_secrets_lease_logged = false;
	channel->independent_secrets_splice_logged = false;
	channel->independent_secrets_close_tried = false;
	channel->independent_secrets_close_at = 0;
	channel->independent_secrets_close_started = 0;
	channel->independent_secrets_over_total = false;
	channel->independent_secrets_close_timer = NULL;
	memset(&channel->their_last_secret, 0,
	       sizeof(channel->their_last_secret));
	channel->state = state;
	channel->opener = opener;
	channel->owner = NULL;
	memset(&channel->billboard, 0, sizeof(channel->billboard));
	channel->billboard.transient = tal_strdup(channel, transient_billboard);
	channel->channel_info = *channel_info;

	if (!log) {
		channel->log = new_logger(channel,
					  peer->ld->log_book,
					  &channel->peer->id,
					  "chan#%"PRIu64,
					  dbid);
	} else
		channel->log = tal_steal(channel, log);
	channel->req_confirmed_ins[LOCAL] = req_confirmed_ins_local;
	channel->req_confirmed_ins[REMOTE] = req_confirmed_ins_remote;
	channel->channel_flags = channel_flags;
	channel->our_config = *our_config;
	channel->minimum_depth = minimum_depth;
	channel->depth = 0;
	channel->next_index[LOCAL] = next_index_local;
	channel->next_index[REMOTE] = next_index_remote;
	channel->next_htlc_id = next_htlc_id;
	/* Set by wallet_htlcs_load_in_for_channel */
	channel->next_their_htlc_id = 0;
	channel->funding = *funding;
	channel->funding_sats = funding_sats;
	channel->funding_spend_watch = NULL;
	channel->inflight_spend_watches = NULL;
	channel->push = push;
	channel->our_funds = our_funds;
	channel->remote_channel_ready = remote_channel_ready;
	channel->scid = tal_dup_or_null(channel, struct short_channel_id, scid);
	channel->old_scids = tal_dup_talarr(channel, struct short_channel_id, old_scids);
	channel->alias[LOCAL] = tal_dup(channel, struct short_channel_id, &alias_local);
	/* All these possible short_channel_id variants go in the lookup table! */
	/* Stub channels all have the same scid though, *and* get loaded from db! */
	if (channel->scid && !is_stub_scid(*channel->scid))
		chanmap_add(peer->ld, channel, *channel->scid);
	if (!is_stub_scid(*channel->alias[LOCAL]))
		chanmap_add(peer->ld, channel, *channel->alias[LOCAL]);
	for (size_t i = 0; i < tal_count(channel->old_scids); i++)
		chanmap_add(peer->ld, channel, channel->old_scids[i]);

	channel->alias[REMOTE] = tal_steal(channel, alias_remote);  /* Haven't gotten one yet. */
	channel->cid = *cid;
	channel->our_msat = our_msat;
	channel->msat_to_us_min = msat_to_us_min;
	channel->msat_to_us_max = msat_to_us_max;
        channel->last_tx = tal_steal(channel, last_tx);
	if (channel->last_tx) {
		channel->last_tx->chainparams = chainparams;
	}
	if (last_sig)
		channel->last_sig = *last_sig;
	channel->last_htlc_sigs = tal_steal(channel, last_htlc_sigs);
	channel->fee_states = dup_fee_states(channel, fee_states);
	channel->shutdown_scriptpubkey[REMOTE]
		= tal_steal(channel, remote_shutdown_scriptpubkey);
	channel->final_key_idx = final_key_idx;
	channel->closing_fee_negotiation_step = 50;
	channel->closing_fee_negotiation_step_unit
		= CLOSING_FEE_NEGOTIATION_STEP_UNIT_PERCENTAGE;
	channel->shutdown_wrong_funding
		= tal_steal(channel, shutdown_wrong_funding);
	channel->closing_feerate_range = NULL;
	if (local_shutdown_scriptpubkey) {
		channel->shutdown_scriptpubkey[LOCAL]
			= tal_steal(channel, local_shutdown_scriptpubkey);
	} else if (anysegwit) {
		channel->shutdown_scriptpubkey[LOCAL]
			= p2tr_for_keyidx(channel, channel->peer->ld,
						channel->final_key_idx);
	} else {
		channel->shutdown_scriptpubkey[LOCAL]
			= p2wpkh_for_keyidx(channel, channel->peer->ld,
						channel->final_key_idx);
	}
	channel->last_was_revoke = last_was_revoke;
	channel->last_sent_commit = tal_steal(channel, last_sent_commit);
	channel->first_blocknum = first_blocknum;
	channel->min_possible_feerate = min_possible_feerate;
	channel->max_possible_feerate = max_possible_feerate;
	channel->local_basepoints = *local_basepoints;
	channel->local_funding_pubkey = *local_funding_pubkey;
	channel->has_future_per_commitment_point = has_future_per_commitment_point;
	channel->feerate_base = feerate_base;
	channel->feerate_ppm = feerate_ppm;
	channel->old_feerate_timeout.ts.tv_sec = 0;
	channel->old_feerate_timeout.ts.tv_nsec = 0;
	channel->remote_upfront_shutdown_script
		= tal_steal(channel, remote_upfront_shutdown_script);
	channel->static_remotekey_start[LOCAL] = local_static_remotekey_start;
	channel->static_remotekey_start[REMOTE] = remote_static_remotekey_start;
	channel->type = tal_steal(channel, type);
	channel->forgets = tal_arr(channel, struct command *, 0);

	channel->lease_expiry = lease_expiry;
	channel->lease_commit_sig = tal_steal(channel, lease_commit_sig);
	channel->lease_chan_max_msat = lease_chan_max_msat;
	channel->lease_chan_max_ppt = lease_chan_max_ppt;
	channel->blockheight_states = dup_height_states(channel, height_states);

	/* DB migration, for example, sets min to 0, max to large: fixup */
	htlc_min = channel->channel_info.their_config.htlc_minimum;
	if (amount_msat_greater(htlc_min, htlc_minimum_msat))
		channel->htlc_minimum_msat = htlc_min;
	else
		channel->htlc_minimum_msat = htlc_minimum_msat;
	htlc_max = htlc_max_possible_send(channel);
	if (amount_msat_less(htlc_max, htlc_maximum_msat))
		channel->htlc_maximum_msat = htlc_max;
	else
		channel->htlc_maximum_msat = htlc_maximum_msat;

	list_add_tail(&peer->channels, &channel->list);
	channel->rr_number = peer->ld->rr_counter++;
	tal_add_destructor(channel, destroy_channel);

	add_channel_to_dbid_map(peer->ld, channel);
	list_head_init(&channel->inflights);

	channel->closer = closer;
	channel->close_attempt_height = close_attempt_height;
	channel->close_blockheight = NULL;
	channel->state_change_cause = reason;
	channel->ignore_fee_limits = ignore_fee_limits;
	channel->last_stable_connection = last_stable_connection;
	channel->stable_conn_timer = NULL;
	channel->onchaind_replay_watches = NULL;
	channel->pre_splice_reserves = NULL;
	channel->earlier_reserves = NULL;
	channel->earlier_reserves_floor = false;
	channel->onchaind_replay_blkid = NULL;
	channel->num_onchain_spent_calls = 0;
	channel->stats = *stats;
	channel->state_changes = tal_steal(channel, state_changes);

 	/* Populate channel->channel_gossip */
	channel_gossip_init(channel, take(peer_update));

	/* scid is NULL when opening a new channel so we don't
	 * need to set error in that case as well */
	if (channel->scid && is_stub_scid(*channel->scid))
		channel->error = towire_errorfmt(peer->ld,
						 &channel->cid,
						 "We can't be together anymore.");
	channel->funding_psbt = tal_steal(channel, funding_psbt);
	channel->withheld = withheld;
	return channel;
}

const char *channel_state_name(const struct channel *channel)
{
	return channel_state_str(channel->state);
}

const char *channel_state_str(enum channel_state state)
{
	for (size_t i = 0; enum_channel_state_names[i].name; i++)
		if (enum_channel_state_names[i].v == state)
			return enum_channel_state_names[i].name;
	return "unknown";
}

#define peer_any_channel(peer, filter, arg, others)		\
	peer_any_channel_((peer),				\
			  typesafe_cb_preargs(bool, void *,		\
					      (filter), (arg),		\
					      const struct channel *),	\
			  (arg),					\
			  others)

struct channel *peer_any_channel_(struct peer *peer,
				  bool (*filter)(const struct channel *,
						 void *arg),
				  void *arg,
				  bool *others)
{
	struct channel *channel, *ret = NULL;

	list_for_each(&peer->channels, channel, list) {
		if (filter && !filter(channel, arg))
			continue;
		/* Already found one? */
		if (ret) {
			*others = true;
		} else {
			if (others)
				*others = false;
			ret = channel;
		}

		/* Don't keep searching if others is NULL (they don't care). */
		if (!others)
			break;
	}
	return ret;
}

static bool filter_by_state(const struct channel *c,
			    bool (*channel_state_filter)(enum channel_state))
{
	return channel_state_filter(c->state);
}

struct channel *peer_any_channel_bystate(struct peer *peer,
					 bool (*channel_state_filter)(enum channel_state),
					 bool *others)
{
	return peer_any_channel(peer,
				filter_by_state, channel_state_filter,
				others);
}

struct channel_inflight *channel_inflight_find(struct channel *channel,
					       const struct bitcoin_txid *txid)
{
	struct channel_inflight *inflight;
	list_for_each(&channel->inflights, inflight, list) {
		if (bitcoin_txid_eq(txid, &inflight->funding->outpoint.txid))
			return inflight;
	}

	return NULL;
}

struct channel *any_channel_by_scid(struct lightningd *ld,
				    struct short_channel_id scid,
				    bool privacy_leak_ok)
{
	const struct scid_to_channel *scc = channel_scid_map_get(ld->channels_by_scid, scid);
	if (!scc)
		return NULL;

	/* BOLT #2:
	 * - MUST always recognize the `alias` as a `short_channel_id` for
	 *   incoming HTLCs to this channel.
	 */
	if (scc->channel->alias[LOCAL]
	    && short_channel_id_eq(scid, *scc->channel->alias[LOCAL]))
		return scc->channel;

	/* BOLT #2:
	 * - if `channel_type` has `option_scid_alias` set:
	 *   - MUST NOT allow incoming HTLCs to this channel using the real
	 *     `short_channel_id`
	 */
	/* This means any scids other than the alias (handled above) cannot be exposed */
	if (!privacy_leak_ok && channel_type_has(scc->channel->type, OPT_SCID_ALIAS))
		return NULL;

	return scc->channel;
}

struct channel *channel_by_dbid(struct lightningd *ld, const u64 dbid)
{
	return channel_dbid_map_get(ld->channels_by_dbid, dbid);
}

struct channel *channel_by_cid(struct lightningd *ld,
			       const struct channel_id *cid)
{
	struct peer *p;
	struct channel *channel;
	struct peer_node_id_map_iter it;

	/* FIXME: Support lookup by cid directly! */
	for (p = peer_node_id_map_first(ld->peers, &it);
	     p;
	     p = peer_node_id_map_next(ld->peers, &it)) {
		if (p->uncommitted_channel) {
			/* We can't use this method for old, uncommitted
			 * channels; there's no "channel" struct here! */
			if (channel_id_eq(&p->uncommitted_channel->cid, cid))
				return NULL;
		}
		list_for_each(&p->channels, channel, list) {
			if (channel_id_eq(&channel->cid, cid)) {
				return channel;
			}
		}
	}
	return NULL;
}

bool channel_id_in_use(struct lightningd *ld,
		       const struct channel_id *cid,
		       const struct channel *ignore)
{
	struct peer *p;
	struct channel *channel;
	struct peer_node_id_map_iter it;
	struct closed_channel_map_iter cc_it;

	for (p = peer_node_id_map_first(ld->peers, &it);
	     p;
	     p = peer_node_id_map_next(ld->peers, &it)) {
		list_for_each(&p->channels, channel, list) {
			if (channel != ignore && channel_id_eq(&channel->cid, cid))
				return true;
		}
	}

	return closed_channel_map_getfirst(ld->closed_channels, cid, &cc_it) != NULL;
}

struct channel *find_channel_by_id(const struct peer *peer,
				   const struct channel_id *cid)
{
	struct channel *c;

	list_for_each(&peer->channels, c, list) {
		if (channel_id_eq(&c->cid, cid))
			return c;
	}
	return NULL;
}

struct channel *find_channel_by_funding_outpoint(const struct peer *peer,
						 const struct bitcoin_outpoint *outpoint)
{
	struct channel *c;

	list_for_each(&peer->channels, c, list) {
		/* Still negotiating: no funding outpoint yet. */
		if (channel_state_open_uncommitted(c->state))
			continue;
		if (bitcoin_outpoint_eq(&c->funding, outpoint))
			return c;
	}
	return NULL;
}

struct channel *find_channel_by_scid(const struct peer *peer,
				     struct short_channel_id scid)
{
	struct channel *c;

	list_for_each(&peer->channels, c, list) {
		if (c->scid && short_channel_id_eq(*c->scid, scid))
			return c;
	}
	return NULL;
}

struct channel *find_channel_by_alias(const struct peer *peer,
				      struct short_channel_id alias,
				      enum side side)
{
	struct channel *c;
	list_for_each(&peer->channels, c, list) {
		if (c->alias[side] && short_channel_id_eq(*c->alias[side], alias))
			return c;
	}
	return NULL;
}

bool have_anchor_channel(struct lightningd *ld)
{
	struct peer *p;
	struct channel *channel;
	struct peer_node_id_map_iter it;

	for (p = peer_node_id_map_first(ld->peers, &it);
	     p;
	     p = peer_node_id_map_next(ld->peers, &it)) {
		if (p->uncommitted_channel) {
			/* FIXME: Assume anchors if supported */
			if (feature_negotiated(ld->our_features,
					       p->their_features,
					       OPT_ANCHORS_ZERO_FEE_HTLC_TX))
				return true;
		}
		list_for_each(&p->channels, channel, list) {
			if (channel_type_has(channel->type,
					     OPT_ANCHORS_ZERO_FEE_HTLC_TX))
				return true;
		}
	}
	return false;
}

bool channel_end_reserve_leniency(struct channel *channel)
{
	if (!channel->earlier_reserves || channel->earlier_reserves_floor)
		return false;

	channel->earlier_reserves = tal_free(channel->earlier_reserves);
	return true;
}

void channel_set_last_tx(struct channel *channel,
			 struct bitcoin_tx *tx,
			 const struct bitcoin_signature *sig)
{
	assert(tx->chainparams);
	channel->last_sig = *sig;
	tal_free(channel->last_tx);
	channel->last_tx = tal_steal(channel, tx);
}

struct channel_state_change *new_channel_state_change(const tal_t *ctx,
						      struct timeabs timestamp,
						      enum channel_state old_state,
						      enum channel_state new_state,
						      enum state_change cause,
						      const char *message TAKES)
{
	struct channel_state_change *c = tal(ctx, struct channel_state_change);
	c->timestamp = timestamp;
	c->old_state = old_state;
	c->new_state = new_state;
	c->cause = cause;
	c->message = tal_strdup(c, message);
	return c;
}

bool channel_important_filter(const struct channel *channel, void *unused)
{
	/* Wants to talk */
	if (!channel_state_wants_peercomms(channel->state))
		return false;

	/* If nothing is committed yet, only maintain connection if
	 * we're the opener */
	if (channel_state_pre_open(channel->state) && channel->opener == REMOTE)
		return false;

	/* If we don't reconnect for private channels. */
	if (!channel->peer->ld->reconnect_private
	    && !(channel->channel_flags & CHANNEL_FLAGS_ANNOUNCE_CHANNEL))
		return false;

	return true;
}

void channel_set_state(struct channel *channel,
		       enum channel_state old_state,
		       enum channel_state state,
		       enum state_change reason,
		       const char *why)
{
	bool was_important;

	/* Does peer currently have an important channel? */
	was_important = peer_any_channel(channel->peer,
					 channel_important_filter, NULL, NULL);

	/* set closer, if known */
	if (channel_state_closing(state) && channel->closer == NUM_SIDES) {
		if (reason == REASON_LOCAL)   channel->closer = LOCAL;
		if (reason == REASON_USER)    channel->closer = LOCAL;
		if (reason == REASON_REMOTE)  channel->closer = REMOTE;
		if (reason == REASON_ONCHAIN) channel->closer = REMOTE;
	}

	/* use or update state_change_cause, if known */
	if (reason != REASON_UNKNOWN)
		channel->state_change_cause = reason;
	else
		reason = channel->state_change_cause;

	log_info(channel->log, "State changed from %s to %s",
		 channel_state_name(channel), channel_state_str(state));
	if (channel->state != old_state)
		fatal("channel state %s should be %s",
		      channel_state_name(channel), channel_state_str(old_state));

	channel->state = state;

	/* TODO(cdecker) Selectively save updated fields to DB */
	wallet_channel_save(channel->peer->ld->wallet, channel);

	/* plugin notification channel_state_changed and DB entry */
	if (state != old_state) {  /* see issue #4029 */
		struct channel_state_change *change;

		change = new_channel_state_change(channel->state_changes,
						  clock_time(),
						  old_state,
						  state,
						  reason,
						  why);
		tal_arr_expand(&channel->state_changes, change);

		wallet_state_change_add(channel->peer->ld->wallet,
					channel->dbid,
					change->timestamp,
					old_state,
					state,
					reason,
					why);
		notify_channel_state_changed(channel->peer->ld,
					     &channel->peer->id,
					     &channel->cid,
					     channel->scid,
					     change->timestamp,
					     old_state,
					     state,
					     reason,
					     why);
	}

	tell_connectd_peer_importance(channel->peer, was_important);
}

const char *channel_change_state_reason_str(enum state_change reason)
{
	switch (reason) {
		case REASON_UNKNOWN:  return "unknown";
		case REASON_LOCAL:    return "local";
		case REASON_USER:     return "user";
		case REASON_REMOTE:   return "remote";
		case REASON_PROTOCOL: return "protocol";
		case REASON_ONCHAIN:  return "onchain";
	}
	abort();
}

static void channel_fail_perm(struct channel *channel,
			      enum state_change reason,
			      const char *why,
			      const struct bitcoin_tx *spent_by)
{
	struct lightningd *ld = channel->peer->ld;

	/* Don't do anything if it's an stub channel because
	 * peer has already closed it unilatelrally. */
	if (channel->scid && is_stub_scid(*channel->scid))
		return;

	log_unusual(channel->log,
		    "Peer permanent failure in %s: %s (reason=%s)",
		    channel_state_name(channel), why,
		    channel_change_state_reason_str(reason));

	/* We can have multiple errors, eg. onchaind failures. */
	if (!channel->error)
		channel->error = towire_errorfmt(channel,
						 &channel->cid, "%s", why);

	/* No splice resumes on a failed channel */
	channel_fail_splice_command(channel, why, false);
	channel_set_owner(channel, NULL);

	if (channel_state_wants_onchain_fail(channel->state) && !channel->withheld) {
		channel_set_state(channel,
				  channel->state,
				  AWAITING_UNILATERAL,
				  reason,
				  why);
	}

	/* BOLT #5:
	 * A node:
	 *   - if a *local commitment transaction* has NOT ever contained a `to_local`
	 *   or HTLC output:
	 *     - MAY simply forget the channel.
	 */
	/* FIXME: We only implement a subset of this; we keep waiting
	 * as long as it was finished opening. */
	if (channel_state_open_uncommitted(channel->state)) {
		/* If we already sent tx_signatures we must not forget the
		 * channel until an input of the negotiated tx is spent (the
		 * BOLT #2 tx_abort receiver rule). */
		if (channel_funding_sigs_sent(channel)) {
			log_unusual(channel->log,
				    "Already sent tx_signatures, remembering"
				    " channel after permanent failure");
			return;
		}
		delete_channel(channel, false);
		return;
	}

	/* Drop non-cooperatively (unilateral) to chain. If we detect
	 * the close from the blockchain, then we can observe
	 * passively, and not broadcast our own unilateral close, as
	 * it doesn't stand a chance anyway. */
	drop_to_chain(ld, channel, false, spent_by);

}

void channel_fail_permanent(struct channel *channel,
			    enum state_change reason,
			    const char *fmt,
			    ...)
{
	va_list ap;
	char *why;

	va_start(ap, fmt);
	why = tal_vfmt(tmpctx, fmt, ap);
	va_end(ap);

	channel_fail_perm(channel, reason, why, NULL);
}

void channel_fail_saw_onchain(struct channel *channel,
			      enum state_change reason,
			      const struct bitcoin_tx *tx,
			      const char *fmt,
			      ...)
{
	va_list ap;
	char *why;
	struct bitcoin_txid txid;

	va_start(ap, fmt);
	why = tal_vfmt(tmpctx, fmt, ap);
	va_end(ap);

	bitcoin_txid(tx, &txid);
	tal_append_fmt(&why, ": onchain txid %s",
		       fmt_bitcoin_txid(tmpctx, &txid));

	channel_fail_perm(channel, reason, why, tx);
}

void channel_fail_forget(struct channel *channel, const char *fmt, ...)
{
	va_list ap;
	char *why;

	assert(channel->opener == REMOTE &&
	       channel->state == CHANNELD_AWAITING_LOCKIN);
	va_start(ap, fmt);
	why = tal_vfmt(tmpctx, fmt, ap);
	va_end(ap);

	/* A peer can only make this channel forgettable before commitment
	 * updates are possible.  Keep the channel if an older or buggy
	 * channeld nevertheless attached an HTLC to it. */
	if (channel_has_htlc_out(channel) || channel_has_htlc_in(channel)) {
		channel_fail_permanent(channel, REASON_PROTOCOL,
				       "Cannot forget channel with HTLCs: %s",
				       why);
		tal_free(why);
		return;
	}

	log_unusual(channel->log, "Peer permanent failure in %s: %s, "
		    "forget channel",
		    channel_state_name(channel), why);

	if (!channel->error)
		channel->error = towire_errorfmt(channel,
						 &channel->cid, "%s", why);

	delete_channel(channel, false);
	tal_free(why);
}

struct channel_inflight *
channel_current_inflight(const struct channel *channel)
{
	/* The last inflight should always be the one in progress */
	return list_tail(&channel->inflights,
			 struct channel_inflight, list);
}

bool channel_funding_sigs_sent(const struct channel *channel)
{
	struct channel_inflight *inflight = channel_current_inflight(channel);
	return inflight && inflight->i_sent_sigs;
}

u32 channel_last_funding_feerate(const struct channel *channel)
{
	struct channel_inflight *inflight;
	inflight = channel_current_inflight(channel);
	if (!inflight)
		return 0;
	return inflight->funding->feerate;
}

bool channel_has_pending_inflights(const struct channel *channel)
{
	struct channel_inflight *inflight;

	list_for_each(&channel->inflights, inflight, list)
		if (!inflight->splice_locked_memonly)
			return true;
	return false;
}

void channel_cleanup_commands(struct channel *channel, const char *why)
{
	if (channel->open_attempt) {
		struct open_attempt *oa = channel->open_attempt;
		if (oa->cmd) {
			/* If we requested this be aborted, it's a success */
			if (oa->aborted) {
				struct json_stream *response;
				response = json_stream_success(oa->cmd);
				json_add_channel_id(response,
						    "channel_id",
						    &channel->cid);
				json_add_bool(response, "channel_canceled",
					      list_empty(&channel->inflights));
				json_add_string(response, "reason", why);
				was_pending(command_success(oa->cmd, response));
			} else
				was_pending(command_fail(oa->cmd, LIGHTNINGD,
							 "%s", why));
		}
		notify_channel_open_failed(channel->peer->ld, &channel->cid);
		channel->open_attempt = tal_free(channel->open_attempt);
	}

	if (channel->openchannel_signed_cmd) {
		was_pending(command_fail(channel->openchannel_signed_cmd,
					 LIGHTNINGD, "%s", why));
		channel->openchannel_signed_cmd = NULL;
	}
}

void channel_internal_error(struct channel *channel, const char *fmt, ...)
{
	va_list ap;
	char *why;

	va_start(ap, fmt);
	why = tal_vfmt(tmpctx, fmt, ap);
	va_end(ap);

	log_broken(channel->log, "Internal error %s: %s",
		   channel_state_name(channel), why);

	channel_cleanup_commands(channel, why);

	/* Nothing ventured, nothing lost! */
	if (channel_state_uncommitted(channel->state)) {
		channel_set_owner(channel, NULL);
		delete_channel(channel, false);
		return;
	}

	/* Don't expose internal error causes to remove unless doing dev */
	if (channel->peer->ld->developer)
		channel_fail_permanent(channel,
				       REASON_LOCAL, "Internal error: %s", why);
	else
		channel_fail_permanent(channel, REASON_LOCAL, "Internal error");
}

void channel_set_billboard(struct channel *channel, bool perm, const char *str)
{
	const char **p;

	if (perm)
		p = &channel->billboard.permanent[channel->state];
	else
		p = &channel->billboard.transient;
	*p = tal_free(*p);

	if (str) {
		*p = tal_fmt(channel, "%s:%s", channel_state_name(channel), str);
		tal_free_if_taken(str);
	}
}

static void channel_err(struct channel *channel, bool disconnect, const char *why)
{
	/* Nothing to do if channel isn't actually owned! */
	if (!channel->owner)
		return;

	log_info(channel->log, "Peer transient failure in %s: %s",
		 channel_state_name(channel), why);

	if (dev_disconnect_permanent(channel->peer->ld)) {
		channel_fail_permanent(channel,
				       REASON_LOCAL,
				       "dev_disconnect permfail");
		return;
	}

	/* Every transient failure drops channeld here, and not every
	 * caller goes through channel_cleanup_commands() first. */
	channel_fail_splice_command(channel, why, true);
	channel_set_owner(channel, NULL);

	/* Force a disconnect in case the issue is with TCP */
	if (disconnect) {
		force_peer_disconnect(channel->peer->ld, channel->peer,
				      "One channel had an error");
	}
}

void channel_fail_transient(struct channel *channel, bool disconnect, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	channel_err(channel, disconnect, tal_vfmt(tmpctx, fmt, ap));
	va_end(ap);
}

bool channel_is_connected(const struct channel *channel)
{
	return channel->owner && channel->owner->talks_to_peer;
}

struct short_channel_id
channel_scid_or_local_alias(const struct channel *chan)
{
	assert(chan->scid != NULL || chan->alias[LOCAL] != NULL);
	if (chan->scid != NULL)
		return *chan->scid;
	else
		return *chan->alias[LOCAL];
}


/* BOLT #4:
 * An _intermediate hop_ MUST NOT, but the _final node_:
 *...
 *   - if it returns a `channel_update`:
 *     - MUST set `short_channel_id` to the `short_channel_id` used
 *       by the incoming onion.
 */
/* So, if the scid doesn't match (redirect or we chose an equivalent
 * channel), we simply don't return an update. */
const u8 *channel_update_for_error(const tal_t *ctx,
				   const struct htlc_in *hin,
				   struct channel *channel)
{
	if (!hin || !hin->payload || !hin->payload->forward_channel)
		return NULL;

	/* We shouldn't have forwarded to the channel if it wasn't
	 * allowed to use that scid, so we can keep it simple here. */
	if ((!channel->alias[LOCAL]
	     || !short_channel_id_eq(*hin->payload->forward_channel, *channel->alias[LOCAL]))
	    && (!channel->scid
		|| !short_channel_id_eq(*hin->payload->forward_channel, *channel->scid))) {
		return NULL;
	}

	return channel_gossip_update_for_error(ctx, channel);
}

