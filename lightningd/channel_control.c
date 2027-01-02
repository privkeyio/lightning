#include "config.h"
#include <ccan/asort/asort.h>
#include <ccan/cast/cast.h>
#include <ccan/tal/str/str.h>
#include <channeld/channeld_wiregen.h>
#include <common/daemon.h>
#include <common/interactivetx.h>
#include <common/json_command.h>
#include <common/psbt_open.h>
#include <common/shutdown_scriptpubkey.h>
#include <common/timeout.h>
#include <common/wire_error.h>
#include <connectd/connectd_wiregen.h>
#include <errno.h>
#include <hsmd/permissions.h>
#include <lightningd/channel.h>
#include <lightningd/channel_control.h>
#include <lightningd/channel_gossip.h>
#include <lightningd/closing_control.h>
#include <lightningd/connect_control.h>
#include <lightningd/dual_open_control.h>
#include <lightningd/feerate.h>
#include <lightningd/hsm_control.h>
#include <lightningd/notification.h>
#include <lightningd/peer_fd.h>
#include <lightningd/peer_htlcs.h>
#include <unistd.h>

struct stfu_result
{
	struct channel_id channel_id;
	struct amount_msat available_funds;
};

struct stfu_req_info {
	/* The channel on which this stfu request was made */
	struct channel_id **channel_ids;
	/* For multi-channel stfu command: the pending result */
	struct stfu_result **results;
};

struct splice_command {
	/* Inside struct lightningd splice_commands. */
	struct list_node list;
	/* Command structure. This is the parent of the splice command. */
	struct command *cmd;
	/* Channel being spliced. */
	struct channel *channel;
	/* The user provided PSBT's version */
	u32 user_psbt_ver;
	/* For multi-channel commands: remaining channels awaiting response.
	 * Allocated on ld -- free when finished. */
	struct stfu_req_info *stfu_req_info;
	/* A splice_init using the STFU some stfu_channels already got */
	bool skip_stfu;
	/* splice_signed: our broadcast of the splice answers it */
	bool signing;
	/* splice_signed: channeld has saved our signatures, so a reconnect
	 * resumes the splice and our broadcast still answers it */
	bool sigs_saved;
	/* splice_signed: the splice its psbt is for */
	struct bitcoin_txid signed_txid;
	/* splice_update: the splice channeld had stored when it started, if
	 * any.  One channeld stores while it runs is its own (see
	 * splice_command_owns()). */
	bool claims_new;
	bool has_prior;
	struct bitcoin_txid prior_txid;
	/* splice_signed with sigs_saved: the bound on waiting for the peer's
	 * signatures, until they come (NULL if splice_sigs_wait is 0) */
	struct oneshot *sigs_timer;
};

static u32 default_feerate(struct lightningd *ld, const struct channel *channel,
			   bool add_offset)
{
	u32 max_feerate;
	bool anchors = channel_type_has_anchors(channel->type);
	u32 feerate = unilateral_feerate(ld->topology, anchors);

	/* Nothing to do if we don't know feerate. */
	if (!feerate)
		return 0;

	/* We only clamp the feerate we propose here, and the opener pays it. */
	max_feerate = our_feerate_max(ld, NULL);

	/* The channel opener should use a slightly higher than minimal feerate
	 * in order to avoid excessive feerate disagreements */
	if (channel->opener == LOCAL) {
		feerate += ld->config.feerate_offset;
		if (feerate > max_feerate)
			feerate = max_feerate;
	}

	return feerate;
}

void channel_update_feerates(struct lightningd *ld, const struct channel *channel)
{
	u8 *msg;
	u32 min_feerate, max_feerate, our_max_feerate;
	bool ignore_fee_limits;
	bool anchors = channel_type_has_anchors(channel->type);
	u32 feerate = default_feerate(ld, channel, (channel->opener == LOCAL));
	u32 feerate_splice = splice_feerate(ld->topology, ld);

	/* Nothing to do if we don't know feerate. */
	if (!feerate)
		return;

	/* For anchors, we just need the commitment tx to relay. */
	if (anchors)
		min_feerate = get_feerate_floor(ld->topology);
	else
		min_feerate = feerate_min(ld, NULL);
	/* max_feerate is what we'll tolerate from them, our_max_feerate what
	 * we're prepared to pay ourselves. */
	max_feerate = feerate_max(ld, NULL);
	our_max_feerate = our_feerate_max(ld, NULL);
	ignore_fee_limits = channel->ignore_fee_limits
		|| ld->config.ignore_fee_limits;

	log_debug(ld->log,
		  "update_feerates: feerate = %u, min=%u, max=%u, our_max=%u,"
		  " penalty=%u, opening=%u, splicing: %u%s",
		  feerate,
		  min_feerate,
		  max_feerate,
		  our_max_feerate,
		  penalty_feerate(ld->topology),
		  opening_feerate(ld->topology),
		  feerate_splice,
		  ignore_fee_limits ? " (limits ignored)" : "");

	msg = towire_channeld_feerates(NULL, feerate,
				       min_feerate,
				       max_feerate,
				       our_max_feerate,
				       ignore_fee_limits,
				       penalty_feerate(ld->topology),
				       opening_feerate(ld->topology),
				       feerate_splice);
	subd_send_msg(channel->owner, take(msg));
}

static void try_update_feerates(struct lightningd *ld, struct channel *channel)
{
	/* No point until funding locked in */
	if (!channel_state_fees_can_change(channel->state))
		return;

	/* Can't if no daemon listening. */
	if (!channel->owner)
		return;

	/* The feerate message is only understood by `channeld` so
	 * don't attempt to send it to other subds*/
	if (!streq(channel->owner->name, "channeld"))
		return;

	channel_update_feerates(ld, channel);
}

static void try_update_blockheight(struct lightningd *ld,
				   struct channel *channel)
{
	u32 blockheight = get_block_height(ld->topology);
	u8 *msg;

	/* We don't update the blockheight for non-leased chans */
	if (channel->lease_expiry == 0)
		return;

	log_debug(channel->log, "attempting update blockheight %s",
		  fmt_channel_id(tmpctx, &channel->cid));

	if (!topology_synced(ld->topology)) {
		log_debug(channel->log, "chain not synced,"
			  " not updating blockheight");
		return;
	}

	/* If they're offline, check that we're not too far behind anyway */
	if (!channel->owner) {
		if (channel->opener == REMOTE) {
			u32 peer_height
				= get_blockheight(channel->blockheight_states,
						  channel->opener, REMOTE);

			/* Lease no longer active, we don't (really) care */
			if (peer_height >= channel->lease_expiry)
				return;

			assert(peer_height + 1008 > peer_height);
			if (peer_height + 1008 < blockheight)
				channel_fail_permanent(channel,
						       REASON_PROTOCOL,
						       "Offline peer is too"
						       " far behind,"
						       " terminating leased"
						       " channel. Our current"
						       " %u, theirs %u",
						       blockheight,
						       peer_height);
		}
		return;
	}

	/* If we're not opened/locked in yet, don't send update */
	if (!channel_state_can_add_htlc(channel->state))
		return;

	log_debug(ld->log, "update_blockheight: height = %u", blockheight);

	msg = towire_channeld_blockheight(NULL, blockheight);
	subd_send_msg(channel->owner, take(msg));
}

void notify_feerate_change(struct lightningd *ld)
{
	struct peer *peer;
	struct peer_node_id_map_iter it;

	for (peer = peer_node_id_map_first(ld->peers, &it);
	     peer;
	     peer = peer_node_id_map_next(ld->peers, &it)) {
		struct channel *channel;

		list_for_each(&peer->channels, channel, list)
			try_update_feerates(ld, channel);
	}

	/* FIXME: We choose not to drop to chain if we can't contact
	 * peer.  We *could* do so, however. */
}

static struct splice_command *splice_command_for_chan(struct lightningd *ld,
						      struct channel *channel)
{
	struct splice_command *cc;

	list_for_each(&ld->splice_commands, cc, list)
		if (channel == cc->channel)
			return cc;

	return NULL;
}

/* splice_signed's answer, once the splice is broadcast or on chain. */
static void splice_signed_succeed(struct splice_command *cc,
				  const struct bitcoin_tx *tx,
				  u32 outnum,
				  const struct wally_psbt *psbt)
{
	struct json_stream *response;
	struct bitcoin_txid txid;
	u8 *tx_bytes = linearize_tx(tmpctx, tx);

	bitcoin_txid(tx, &txid);
	response = json_stream_success(cc->cmd);
	json_add_hex(response, "tx", tx_bytes, tal_bytelen(tx_bytes));
	json_add_txid(response, "txid", &txid);
	json_add_u32(response, "outnum", outnum);
	json_add_psbt(response, "psbt", psbt);
	was_pending(command_success(cc->cmd, response));
}

/* A splice command fails, but its splice may still confirm (@because says
 * why).  Say so, with its own code, and the splice's txid.  If we have the
 * signed splice (tx, and its psbt), it goes in the data too, so it can be
 * broadcast by hand. */
static struct command_result *
splice_may_confirm_failure(struct command *cmd,
			   const struct bitcoin_txid *txid,
			   const char *why,
			   const char *because,
			   const struct bitcoin_tx *tx,
			   const struct wally_psbt *psbt)
{
	struct json_stream *js;

	js = json_stream_fail(cmd, SPLICE_MAY_BE_COMMITTED,
			      tal_fmt(tmpctx, "Splice command failed: %s;"
				      " %s, so it may still confirm",
				      why, because));
	json_add_txid(js, "txid", txid);
	if (tx) {
		u8 *tx_bytes = linearize_tx(tmpctx, tx);
		json_add_hex(js, "tx", tx_bytes, tal_bytelen(tx_bytes));
	}
	if (psbt)
		json_add_psbt(js, "psbt", psbt);
	json_object_end(js);
	return command_failed(cmd, js);
}

/* A splice_signed fails with our signatures saved: the peer may hold them,
 * and so may broadcast the splice. */
static struct command_result *
splice_signed_saved_failure(struct command *cmd,
			    const struct bitcoin_txid *txid,
			    const char *why,
			    const struct bitcoin_tx *tx,
			    const struct wally_psbt *psbt)
{
	return splice_may_confirm_failure(cmd, txid, why,
					  tal_fmt(tmpctx, "the peer may hold"
						  " our signatures for splice"
						  " %s",
						  fmt_bitcoin_txid(tmpctx,
								   txid)),
					  tx, psbt);
}

/* The splice channeld stored, if it finishes it at the next reconnect
 * without the user: as for one that needs no more of their signatures (a
 * splice-out, say), see missing_user_signatures() in channeld.  NULL if
 * there is none, or it is finished. */
static const struct channel_inflight *
splice_finishes_alone(const struct channel *channel)
{
	const struct channel_inflight *inflight;

	inflight = channel_current_inflight(channel);
	if (!inflight || !inflight->funding_psbt
	    || (inflight->last_tx && inflight->remote_tx_sigs))
		return NULL;
	if (psbt_missing_role_sigs(inflight->funding_psbt,
				   inflight->i_am_initiator
				   ? TX_INITIATOR : TX_ACCEPTER,
				   &channel->funding))
		return NULL;
	return inflight;
}

/* Is @inflight the splice @cc made or signs?  For splice_signed, the one its
 * psbt is for; for splice_update, one channeld stored while it ran.  Not any
 * other command's, nor one the peer started: a command mustn't report as
 * its own a splice it never asked for. */
static bool splice_command_owns(const struct splice_command *cc,
				const struct channel_inflight *inflight)
{
	const struct bitcoin_txid *txid = &inflight->funding->outpoint.txid;

	if (cc->signing)
		return bitcoin_txid_eq(txid, &cc->signed_txid);
	if (!cc->claims_new)
		return false;
	return !cc->has_prior || !bitcoin_txid_eq(txid, &cc->prior_txid);
}

/* A splice command whose signatures channeld hasn't saved fails as channeld
 * goes (or the peer errors).  If a reconnect follows (@resumable) and
 * finishes the splice it made or signs by itself, that may still confirm:
 * say so.  Otherwise, it can't. */
static void splice_command_fail_unsaved(struct splice_command *cc,
					const char *why,
					bool resumable)
{
	const struct channel_inflight *inflight;

	inflight = resumable ? splice_finishes_alone(cc->channel) : NULL;
	if (inflight && !splice_command_owns(cc, inflight))
		inflight = NULL;
	if (inflight) {
		const struct bitcoin_txid *txid = &inflight->funding->outpoint.txid;

		was_pending(splice_may_confirm_failure(cc->cmd, txid, why,
						       tal_fmt(tmpctx, "splice"
							       " %s needs no"
							       " more of our"
							       " signatures"
							       " and the next"
							       " reconnect"
							       " finishes it",
							       fmt_bitcoin_txid(tmpctx,
										txid)),
						       NULL, NULL));
		return;
	}
	was_pending(command_fail(cc->cmd, SPLICE_CHANNEL_ERROR,
				 "Splice command failed: %s", why));
}

static void splice_signed_fail_saved(struct splice_command *cc,
				     const char *why,
				     const struct bitcoin_tx *tx,
				     const struct wally_psbt *psbt)
{
	was_pending(splice_signed_saved_failure(cc->cmd, &cc->signed_txid,
						why, tx, psbt));
}

/* The splice was aborted.  The peer can still broadcast one it holds our
 * signatures for, so a splice_signed that saved them says so, unless the
 * abort deleted that very splice (deleted): channeld takes no abort of one
 * whose signatures it sent, so that one can't confirm. */
static void splice_command_aborted(struct splice_command *cc,
				   const char *reason,
				   const struct bitcoin_txid *deleted)
{
	if (cc->signing && cc->sigs_saved
	    && !(deleted && bitcoin_txid_eq(deleted, &cc->signed_txid)))
		splice_signed_fail_saved(cc, reason, NULL, NULL);
	else
		was_pending(command_fail(cc->cmd, SPLICE_ABORT, "%s", reason));
}

static void splice_sigs_timeout(struct splice_command *cc)
{
	splice_signed_fail_saved(cc,
				 tal_fmt(tmpctx, "the peer's signatures have"
					 " not come in the %u seconds since"
					 " ours were saved",
					 cc->channel->peer->ld->splice_sigs_wait),
				 NULL, NULL);
}

static void handle_splice_funding_error(struct lightningd *ld,
					 struct channel *channel,
					 const u8 *msg)
{
	struct splice_command *cc;
	struct amount_msat funding, req_funding;
	bool opener_error;

	if (!fromwire_channeld_splice_funding_error(msg, &funding,
						    &req_funding,
						    &opener_error)) {
		channel_internal_error(channel,
				       "bad channeld_splice_feerate_error %s",
				       tal_hex(channel, msg));
		return;
	}

	cc = splice_command_for_chan(ld, channel);
	if (cc) {
		was_pending(command_fail(cc->cmd, SPLICE_FUNDING_LOW,
					 "%s provided %s but committed to %s.",
					 opener_error ? "You" : "Peer",
					 fmt_amount_msat(tmpctx, funding),
					 fmt_amount_msat(tmpctx, req_funding)));
	}
	else {
		log_peer_unusual(ld->log, &channel->peer->id,
				 "Splice funding too low. %s provided but %s"
				 " commited to %s",
				 opener_error ? "peer" : "you",
				 fmt_amount_msat(tmpctx, funding),
				 fmt_amount_msat(tmpctx, req_funding));
	}
}

static void handle_splice_state_error(struct lightningd *ld,
				      struct channel *channel,
				      const u8 *msg)
{
	struct splice_command *cc;
	char *error_msg;

	if (!fromwire_channeld_splice_state_error(tmpctx, msg, &error_msg)) {
		channel_internal_error(channel,
				       "bad channeld_splice_state_error %s",
				       tal_hex(channel, msg));
		return;
	}

	cc = splice_command_for_chan(ld, channel);
	if (!cc) {
		log_peer_unusual(ld->log, &channel->peer->id,
				 "Splice state error: %s", error_msg);
		return;
	}

	/* channeld can refuse a splice_signed whose splice still confirms: one
	 * that came during a reconnect, which resumes the splice without it.
	 * If our signatures for it have gone out, or it needs no more of them
	 * (so the reconnect finishes it), say so, with its txid, rather than
	 * let the caller take it for failed and splice again. */
	if (cc->signing) {
		const struct channel_inflight *inflight;

		inflight = channel_inflight_find(channel, &cc->signed_txid);
		if (inflight && inflight->i_sent_sigs) {
			was_pending(splice_signed_saved_failure(cc->cmd,
								&cc->signed_txid,
								error_msg, NULL,
								inflight->remote_tx_sigs
								? inflight->funding_psbt
								: NULL));
			return;
		}
		if (inflight && inflight == splice_finishes_alone(channel)) {
			was_pending(splice_may_confirm_failure(cc->cmd,
							       &cc->signed_txid,
							       error_msg,
							       tal_fmt(tmpctx, "splice"
								       " %s needs no"
								       " more of our"
								       " signatures and"
								       " the reconnect"
								       " finishes it",
								       fmt_bitcoin_txid(tmpctx,
											&cc->signed_txid)),
							       NULL, NULL));
			return;
		}
	}

	was_pending(command_fail(cc->cmd, SPLICE_STATE_ERROR, "%s", error_msg));
}

static void handle_splice_feerate_error(struct lightningd *ld,
					 struct channel *channel,
					 const u8 *msg)
{
	struct splice_command *cc;
	struct amount_msat fee;
	bool too_high;
	char *error_msg;

	if (!fromwire_channeld_splice_feerate_error(msg, &fee, &too_high)) {
		channel_internal_error(channel,
				       "bad fromwire_channeld_splice_feerate_error %s",
				       tal_hex(channel, msg));
		return;
	}

	cc = splice_command_for_chan(ld, channel);
	if (cc) {
		if (too_high)
			error_msg = tal_fmt(tmpctx, "Feerate too high. Do you "
				      "really want to spend %s on fees?",
				      fmt_amount_msat(tmpctx, fee));
		else
			error_msg = tal_fmt(tmpctx, "Feerate too low. Your "
				      "funding only provided %s in fees",
				      fmt_amount_msat(tmpctx, fee));

		was_pending(command_fail(cc->cmd,
					 too_high ? SPLICE_HIGH_FEE : SPLICE_LOW_FEE,
					 "%s", error_msg));
	}
	else {
		log_peer_unusual(ld->log, &channel->peer->id, "Peer gave us a"
				 " splice pkg with too low of feerate (fee was"
				 " %s), we rejected it.",
				 fmt_amount_msat(tmpctx, fee));
	}
}

static void handle_splice_abort(struct lightningd *ld,
				struct channel *channel,
				const u8 *msg)
{
	struct splice_command *cc;
	struct peer *peer = channel->peer;
	bool did_i_abort;
	struct bitcoin_outpoint *outpoint;
	struct channel_inflight *inflight;
	char *reason;
	const u8 *error;
	struct peer_fd *pfd;
	int other_fd;

	if (!fromwire_channeld_splice_abort(tmpctx, msg, &did_i_abort,
					    &outpoint, &reason)) {
		channel_internal_error(channel,
				       "bad fromwire_channeld_splice_abort %s",
				       tal_hex(channel, msg));
		return;
	}

	if (outpoint) {
		inflight = list_tail(&channel->inflights,
				     struct channel_inflight,
				     list);
		if (!inflight
		    || !bitcoin_outpoint_eq(outpoint,
					    &inflight->funding->outpoint)) {
			cc = splice_command_for_chan(ld, channel);
			if (cc)
				splice_command_aborted(cc, reason, NULL);
			channel_internal_error(channel,
					       "abort outpoint %s does not"
					       " match ours %s",
					       fmt_bitcoin_outpoint(tmpctx,
								    outpoint),
					       inflight
					       ? fmt_bitcoin_outpoint(tmpctx,
								      &inflight->funding->outpoint)
					       : "(none)");
			return;
		}

		wallet_inflight_del(ld->wallet, channel, inflight);
		tal_free(inflight);
	}

	cc = splice_command_for_chan(ld, channel);
	if (cc)
		splice_command_aborted(cc, reason,
				       outpoint ? &outpoint->txid : NULL);
	else
		log_peer_unusual(ld->log, &peer->id, "Splice aborted"
				 " %s", reason);

	log_debug(channel->log,
		  "Restarting channeld after tx_abort on %s channel",
		  channel_state_name(channel));

	pfd = sockpair(tmpctx, channel, &other_fd, &error);
	if (!pfd) {
		/* Get connectd to send error and close. */
		subd_send_msg(ld->connectd,
			      take(towire_connectd_peer_send_msg(NULL,
								 &peer->id,
								 peer->connectd_counter,
								 error)));
		subd_send_msg(ld->connectd,
			      take(towire_connectd_disconnect_peer(NULL,
								&peer->id,
								peer->connectd_counter)));
		return;
	}

	if (peer_start_channeld(channel, pfd, NULL, false)) {
		connectd_connect_subd(peer, &channel->cid, other_fd);
		/* If max-independent-secrets was reached while the splice was
		 * pending, its close waited for the splice; with the splice
		 * gone it can start now, rather than at the next
		 * revocation. */
		check_independent_secrets_cap(channel);
	} else {
		log_info(channel->log, "peer_start_channeld failed");
		close(other_fd);
	}
}

/* When channeld finishes processing the `splice_init` command, this is called */
static void handle_splice_confirmed_init(struct lightningd *ld,
					 struct channel *channel,
					 const u8 *msg)
{
	struct splice_command *cc;
	struct wally_psbt *psbt;

	if (!fromwire_channeld_splice_confirmed_init(tmpctx, msg, &psbt)) {
		channel_internal_error(channel,
				       "bad splice_confirmed_init %s",
				       tal_hex(channel, msg));
		return;
	}

	cc = splice_command_for_chan(ld, channel);
	if (!cc) {
		channel_internal_error(channel, "splice_confirmed_init"
				       " received without an active command %s",
				       tal_hex(channel, msg));
		return;
	}

	if (psbt->version != cc->user_psbt_ver
	     && !psbt_set_version(psbt, cc->user_psbt_ver)) {
		channel_internal_error(channel, "Splice failed to convert from"
				       " internal version "PRIu32" to user"
				       " version "PRIu32, psbt->version,
				       cc->user_psbt_ver);
		/* That failed the command, and freed it */
		return;
	}

	struct json_stream *response = json_stream_success(cc->cmd);
	json_add_string(response, "psbt", fmt_wally_psbt(tmpctx, psbt));

	was_pending(command_success(cc->cmd, response));
}

/* Channeld sends us this in response to a user's `splice_update` request */
static void handle_splice_confirmed_update(struct lightningd *ld,
					   struct channel *channel,
					   const u8 *msg)
{
	struct splice_command *cc;
	struct wally_psbt *psbt;
	bool commitments_secured, signatures_secured;

	if (!fromwire_channeld_splice_confirmed_update(tmpctx,
						       msg,
						       &psbt,
						       &commitments_secured,
						       &signatures_secured)) {
		channel_internal_error(channel,
				       "bad splice_confirmed_update %s",
				       tal_hex(channel, msg));
		return;
	}

	cc = splice_command_for_chan(ld, channel);
	if (!cc) {
		channel_internal_error(channel, "splice_update_confirmed"
				       " received without an active command %s",
				       tal_hex(channel, msg));
		return;
	}

	if (psbt->version != cc->user_psbt_ver
	     && !psbt_set_version(psbt, cc->user_psbt_ver)) {
		channel_internal_error(channel, "Splice failed to convert from"
				       " internal version "PRIu32" to user"
				       " version "PRIu32, psbt->version,
				       cc->user_psbt_ver);
		/* That failed the command, and freed it */
		return;
	}

	struct json_stream *response = json_stream_success(cc->cmd);
	json_add_string(response, "psbt", fmt_wally_psbt(tmpctx, psbt));
	json_add_bool(response, "commitments_secured", commitments_secured);
	json_add_bool(response, "signatures_secured", signatures_secured);

	was_pending(command_success(cc->cmd, response));
}

/* Channeld uses this to request the funding transaction for help building the
 * splice tx */
static void handle_splice_lookup_tx(struct lightningd *ld,
				    struct channel *channel,
				    const u8 *msg)
{
	struct bitcoin_txid txid;
	struct bitcoin_tx *tx;
	u8 *outmsg;

	if (!fromwire_channeld_splice_lookup_tx(msg, &txid)) {
		channel_internal_error(channel,
				       "bad splice_lookup_tx %s",
				       tal_hex(channel, msg));
		return;
	}

	tx = wallet_transaction_get(tmpctx, ld->wallet, &txid);

	if (!tx) {
		channel_internal_error(channel,
				       "channel control unable to find txid %s",
				       fmt_bitcoin_txid(tmpctx, &txid));
		return;
	}

	outmsg = towire_channeld_splice_lookup_tx_result(NULL, tx);
	subd_send_msg(channel->owner, take(outmsg));
}

/* Extra splice data we want to store for bitcoin send tx interface */
struct send_splice_info
{
	struct channel *channel;
	const struct bitcoin_tx *final_tx;
	u32 output_index;
	const char *err_msg;
	const struct wally_psbt *psbt;
	/* The command pending when we broadcast, until it completes */
	struct splice_command *cc;
};

static void clear_info_cc(struct splice_command *cc,
			  struct send_splice_info *info)
{
	info->cc = NULL;
}

static void destroy_send_splice_info(struct send_splice_info *info)
{
	if (info->cc)
		tal_del_destructor2(info->cc, clear_info_cc, info);
}

static void handle_tx_broadcast(struct send_splice_info *info)
{
	struct lightningd *ld = info->channel->peer->ld;

	/* This might have spent UTXOs from our wallet */
	if (wallet_extract_owned_outputs(ld->wallet,
					 info->final_tx->wtx, false,
					 NULL, NULL)) {
		wallet_transaction_add(ld->wallet, info->final_tx->wtx, 0, 0);
	}

	if (info->cc)
		splice_signed_succeed(info->cc, info->final_tx,
				      info->output_index, info->psbt);
}

/* Succeeds if the utxo was found in the mempool or in the utxo set. If it's in
 * a block and spent it will fail but we're okay with that here. */
static void check_utxo_block(struct bitcoind *bitcoind UNUSED,
			     const struct bitcoin_tx_output *txout,
			     void *arg)
{
	struct send_splice_info *info = arg;
	struct splice_command *cc;

	if(!txout) {
		/* Only a splice_signed whose signatures went out waits on our
		 * broadcast (handle_splice_confirmed_signed()), and the peer
		 * holds them, so the splice may still confirm. */
		cc = info->cc;
		if (cc)
			splice_signed_fail_saved(cc,
						 tal_fmt(tmpctx, "error"
							 " broadcasting it: %s",
							 info->err_msg),
						 info->final_tx, info->psbt);

		log_unusual(info->channel->log,
			    "Error broadcasting splice"
			    " %s. Unsent tx discarded"
			    " %s.",
			    info->err_msg,
			    info->final_tx && info->final_tx->wtx ?
				    fmt_wally_tx(tmpctx,
					         info->final_tx->wtx)
				    : "NULL");
	}
	else
		handle_tx_broadcast(info);

	tal_free(info);
}

/* Callback for after the splice tx is sent to bitcoind */
static void send_splice_tx_done(struct bitcoind *bitcoind UNUSED,
				bool success, const char *msg,
				struct send_splice_info *info)
{
	struct lightningd *ld = info->channel->peer->ld;
	struct bitcoin_outpoint outpoint;

	bitcoin_txid(info->final_tx, &outpoint.txid);
	outpoint.n = info->output_index;

	if (!success) {
		info->err_msg = tal_strdup(info, msg);
		bitcoind_getutxout(info, ld->topology->bitcoind, &outpoint,
				   check_utxo_block, info);
	} else {
		handle_tx_broadcast(info);
		tal_free(info);
	}
}

/* Where the splice tx gets finally transmitted to the chain */
static void send_splice_tx(struct channel *channel,
			   const struct bitcoin_tx *tx,
			   struct splice_command *cc,
			   u32 output_index,
			   struct wally_psbt *psbt)
{
	struct lightningd *ld = channel->peer->ld;
	u8* tx_bytes = linearize_tx(tmpctx, tx);

	log_debug(channel->log,
		  "Broadcasting splice tx %s for channel %s. Final weight %zu",
		  tal_hex(tmpctx, tx_bytes),
		  fmt_channel_id(tmpctx, &channel->cid),
		  bitcoin_tx_weight(tx));

	struct send_splice_info *info = tal(NULL, struct send_splice_info);

	info->channel = channel;
	info->final_tx = tal_steal(info, tx);
	info->output_index = output_index;
	info->err_msg = NULL;
	info->psbt = psbt;
	info->cc = cc;
	if (cc)
		tal_add_destructor2(cc, clear_info_cc, info);
	tal_add_destructor(info, destroy_send_splice_info);

	bitcoind_sendrawtx(ld->topology->bitcoind,
			   ld->topology->bitcoind,
			   cc ? cc->cmd->id : NULL,
			   tal_hex(tmpctx, tx_bytes),
			   false,
			   send_splice_tx_done, info);
}

/* A splice over several channels is one tx.  Once it's fully signed here,
 * give the other channels' inflights for it its witnesses: one whose
 * splice_signed never reached channeld (its peer dropped first) lacks our
 * wallet's signatures, and at a reconnect channeld resumes a splice only if
 * none of ours is missing.  Otherwise it aborts it, which the peer refuses
 * once it has sent its tx_signatures, and the channel closes.  Each keeps
 * its own funding input as it is: its channeld signs that.
 *
 * The tx is about to be broadcast, so such a channel awaits the splice too,
 * as its splice_signed would have made it: watch it now.  Its channeld may
 * only resume the splice after the tx is mined, and a watch started then
 * wouldn't see it, nor would one in CHANNELD_NORMAL be kept. */
static void splice_share_witnesses(struct lightningd *ld,
				   const struct channel *channel,
				   const struct bitcoin_tx *tx,
				   const struct bitcoin_txid *txid)
{
	struct peer *peer;
	struct peer_node_id_map_iter it;

	for (peer = peer_node_id_map_first(ld->peers, &it);
	     peer;
	     peer = peer_node_id_map_next(ld->peers, &it)) {
		struct channel *other;

		list_for_each(&peer->channels, other, list) {
			struct channel_inflight *inflight;
			struct wally_psbt *psbt;
			bool changed = false;

			if (other == channel)
				continue;
			inflight = channel_inflight_find(other, txid);
			if (!inflight || !inflight->funding_psbt)
				continue;
			psbt = inflight->funding_psbt;
			if (psbt->num_inputs != tx->wtx->num_inputs)
				continue;

			tal_wally_start();
			for (size_t i = 0; i < psbt->num_inputs; i++) {
				const struct wally_tx_input *in = &tx->wtx->inputs[i];
				struct bitcoin_outpoint outpoint;

				wally_tx_input_get_txid(in, &outpoint.txid);
				outpoint.n = in->index;
				if (bitcoin_outpoint_eq(&outpoint, &other->funding)
				    || !in->witness || !in->witness->num_items
				    || psbt->inputs[i].final_witness)
					continue;
				if (wally_psbt_input_set_final_witness(&psbt->inputs[i],
								       in->witness)
				    == WALLY_OK)
					changed = true;
			}
			tal_wally_end(psbt);

			if (changed) {
				log_debug(other->log, "Splice %s signed by"
					  " channel %s: taking its witnesses",
					  fmt_bitcoin_txid(tmpctx, txid),
					  fmt_channel_id(tmpctx, &channel->cid));
				wallet_inflight_save(ld->wallet, inflight);
			}
			if (other->state == CHANNELD_NORMAL)
				channel_set_state(other, CHANNELD_NORMAL,
						  CHANNELD_AWAITING_SPLICE,
						  REASON_USER,
						  "Splice signed on another"
						  " channel");
			if (other->state == CHANNELD_AWAITING_SPLICE
			    || other->state == CHANNELD_SHUTTING_DOWN)
				watch_splice_inflight(ld, inflight);
		}
	}
}

/* After channeld have all the signatures it sends the result to us here */
static void handle_splice_confirmed_signed(struct lightningd *ld,
					   struct channel *channel,
					   const u8 *msg)
{
	struct splice_command *cc;
	struct bitcoin_tx *tx;
	struct bitcoin_txid txid;
	struct channel_inflight *inflight;
	u32 output_index;

	if (!fromwire_channeld_splice_confirmed_signed(tmpctx, msg, &tx,
						       &output_index)) {

		channel_internal_error(channel,
				       "bad splice_confirmed_signed %s",
				       tal_hex(channel, msg));
		return;
	}

	bitcoin_txid(tx, &txid);
	inflight = channel_inflight_find(channel, &txid);
	if (!inflight) {
		channel_internal_error(channel, "Unable to load inflight for"
				       " splice_confirmed_signed txid %s",
				       fmt_bitcoin_txid(tmpctx, &txid));
		return;
	}

	inflight->remote_tx_sigs = true;
	wallet_inflight_save(ld->wallet, inflight);
	splice_share_witnesses(ld, channel, tx, &txid);

	if (channel->state != CHANNELD_AWAITING_SPLICE
	    && channel->state != CHANNELD_SHUTTING_DOWN) {
		log_debug(channel->log,
			  "Would broadcast splice, but state %s"
			  " isn't CHANNELD_AWAITING_SPLICE or"
			  " CHANNELD_SHUTTING_DOWN",
			  channel_state_name(channel));
		return;
	}

	/* Only a splice_signed waits on our broadcast, and only for the
	 * splice it signed: another that completes meanwhile (say a
	 * peer-started RBF, after a reconnect) may not spend the caller's
	 * inputs.  As in splice_found(). */
	cc = splice_command_for_chan(ld, channel);
	if (cc && !(cc->signing && cc->sigs_saved
		    && bitcoin_txid_eq(&cc->signed_txid, &txid)))
		cc = NULL;

	/* The peer's signatures are in, so it no longer waits for them: our
	 * broadcast answers it, however long that takes. */
	if (cc)
		cc->sigs_timer = tal_free(cc->sigs_timer);

	send_splice_tx(channel, tx, cc, output_index, inflight->funding_psbt);
}

static enum watch_result splice_depth_cb(struct lightningd *ld,
					 unsigned int depth,
					 struct channel_inflight *inflight)
{
	/* Usually, we're here because we're awaiting a splice, but
	 * we could also mutual shutdown, or that weird splice_locked_memonly
	 * hack...  channeld holds a shutdown until the splice locks, so
	 * keep telling it the depth. */
	if (inflight->channel->state != CHANNELD_AWAITING_SPLICE
	    && inflight->channel->state != CHANNELD_SHUTTING_DOWN) {
		log_debug(inflight->channel->log, "Splice inflight event but not"
			  " in AWAITING_SPLICE, ending watch of txid %s",
			 fmt_bitcoin_txid(tmpctx, &inflight->funding->outpoint.txid));
		return DELETE_WATCH;
	}

	if (inflight->channel->owner) {
		log_debug(inflight->channel->log, "splice_depth_cb: sending funding depth scid: %s",
			  fmt_short_channel_id(tmpctx, *inflight->scid));
		subd_send_msg(inflight->channel->owner,
			      take(towire_channeld_funding_depth(
					   NULL, inflight->scid,
					   depth, true,
					   &inflight->funding->outpoint.txid)));
	}

	/* channeld will tell us when splice is locked in: we'll clean
	 * this watch up then. */
	return KEEP_WATCHING;
}

/* Reorged out?  OK, we're not committed yet. */
static enum watch_result splice_reorged_cb(struct lightningd *ld, struct channel_inflight *inflight)
{
	log_unusual(inflight->channel->log, "Splice inflight txid %s reorged out",
		    fmt_bitcoin_txid(tmpctx, &inflight->funding->outpoint.txid));
	inflight->scid = tal_free(inflight->scid);
	return DELETE_WATCH;
}

/* We see this tx output spend to the splice funding address. */
static void splice_found(struct lightningd *ld,
			 const struct bitcoin_tx *tx,
			 u32 outnum,
			 const struct txlocator *loc,
			 struct channel_inflight *inflight)
{
	struct splice_command *cc;

	/* The peer can broadcast the splice without sending us its
	 * signatures: on chain, it answers the splice_signed that signed it
	 * as our broadcast would. */
	cc = splice_command_for_chan(ld, inflight->channel);
	if (cc && cc->signing && cc->sigs_saved
	    && bitcoin_txid_eq(&cc->signed_txid,
			       &inflight->funding->outpoint.txid))
		splice_signed_succeed(cc, tx, outnum, inflight->funding_psbt);

	/* splice_depth_cb stops watching once the channel has failed, so a
	 * reorg may not have cleared this. */
	tal_free(inflight->scid);
	inflight->scid = tal(inflight, struct short_channel_id);

	if (!mk_short_channel_id(inflight->scid,
				 loc->blkheight, loc->index,
				 inflight->funding->outpoint.n)) {
		inflight->scid = tal_free(inflight->scid);
		channel_fail_permanent(inflight->channel,
				       REASON_LOCAL,
				       "Invalid funding scid %u:%u:%u",
				       loc->blkheight, loc->index,
				       inflight->funding->outpoint.n);
		return;
	}

	/* We will almost immediately get called, which is what we want! */
	watch_blockdepth(inflight, ld->topology, loc->blkheight,
			 splice_depth_cb,
			 splice_reorged_cb,
			 inflight);
}

void watch_splice_inflight(struct lightningd *ld,
			   struct channel_inflight *inflight)
{
	const u8 *funding_wscript = bitcoin_redeem_2of2(tmpctx,
							&inflight->channel->local_funding_pubkey,
							inflight->funding->splice_remote_funding);

	log_info(inflight->channel->log, "Watching splice inflight %s",
		 fmt_bitcoin_txid(tmpctx,
				  &inflight->funding->outpoint.txid));

	watch_scriptpubkey(inflight, ld->topology,
			   take(scriptpubkey_p2wsh(NULL, funding_wscript)),
			   &inflight->funding->outpoint,
			   inflight->funding->total_funds,
			   splice_found,
			   inflight);
}

static void handle_splice_sending_sigs(struct lightningd *ld,
				       struct channel *channel,
				       const u8 *msg)
{
	struct splice_command *cc;
	struct bitcoin_txid txid;
	struct channel_inflight *inflight;

	if (!fromwire_channeld_splice_sending_sigs(msg, &txid)) {

		channel_internal_error(channel,
				       "bad splice_confirmed_signed %s",
				       tal_hex(channel, msg));
		return;
	}

	inflight = channel_inflight_find(channel, &txid);
	if (!inflight) {
		channel_internal_error(channel, "Unable to load inflight for"
				       " splice_confirmed_signed txid %s",
				       fmt_bitcoin_txid(tmpctx, &txid));
		return;
	}

	/* We can get here because of a splice RBF or because re-signing during
	 * or because of a splice RBF. In the latter case, we will be adding
	 * adding a harmless second txid watch on the inflight.  A close
	 * requested meanwhile stays: channeld holds the shutdown until the
	 * splice locks. */
	if (channel->state != CHANNELD_SHUTTING_DOWN) {
		if (channel->state != CHANNELD_NORMAL
			&& channel->state != CHANNELD_AWAITING_SPLICE) {
			log_unusual(channel->log, "Setting state to"
				    " CHANNELD_AWAITING_SPLICE but existing channel"
				    " state is unexpected value %s",
				    channel_state_str(channel->state));
		}

		cc = splice_command_for_chan(ld, channel);
		/* If matching user command found, this was a user intiated splice */
		channel_set_state(channel,
				  channel->state,
				  CHANNELD_AWAITING_SPLICE,
				  cc ? REASON_USER : REASON_REMOTE,
				  "Splice signatures sent");
	}

	watch_splice_inflight(ld, inflight);

	if (ld->dev_splice_exit_before_sending_sigs) {
		log_unusual(channel->log, "dev-splice-exit-before-sending-sigs:"
			    " exiting before replying to channeld");
		exit(1);
	}

	/* subd only writes this after the transaction commits */
	subd_send_msg(channel->owner,
		      take(towire_channeld_splice_sending_sigs_reply(NULL)));
}

static void scid_updated(struct channel *channel)
{
	if (channel->channel_flags & CHANNEL_FLAGS_ANNOUNCE_CHANNEL)
		tell_connectd_scid(channel->peer->ld, *channel->scid, &channel->peer->id);

	wallet_channel_save(channel->peer->ld->wallet, channel);
}

/* You must call scid_updated after this! */
static void change_scid(struct channel *channel,
			struct short_channel_id scid)
{
	struct short_channel_id old_scid = *channel->scid;

	/* We freaked out if required when original was
	 * removed, so just update now */
	log_info(channel->log, "Short channel id changed from %s->%s",
		 fmt_short_channel_id(tmpctx, *channel->scid),
		 fmt_short_channel_id(tmpctx, scid));
	channel_set_scid(channel, &scid);
	/* In case we broadcast it before (e.g. splice!) */
	channel_add_old_scid(channel, old_scid);
	channel_gossip_scid_changed(channel);
}

void channel_apply_scid(struct channel *channel,
			const struct bitcoin_outpoint *outpoint,
			struct short_channel_id scid)
{
	struct lightningd *ld = channel->peer->ld;

	/* No change?  Great. */
	if (channel->scid && short_channel_id_eq(*channel->scid, scid))
		return;

	/* Gossip already has a closing channel dying under its scid: a
	 * candidate adopted while closing (a splice mined in place of the
	 * mutual close) doesn't change that. */
	if (channel->scid && channel_state_closing(channel->state))
		return;

	if (!channel->scid) {
		wallet_annotate_txout(ld->wallet, outpoint,
				      TX_CHANNEL_FUNDING, channel->dbid);
		channel_set_scid(channel, &scid);

		/* If we have a zeroconf channel, i.e., no scid yet
		 * but have exchange `channel_ready` messages, then we
		 * need to fire a second time, in order to trigger the
		 * `coin_movement` event. This is a subset of the
		 * `lockin_complete` function called from
		 * AWAITING_LOCKIN->NORMAL otherwise. */
		if (channel->minimum_depth == 0)
			lockin_has_completed(channel, false);

	} else {
		change_scid(channel, scid);
	}

	scid_updated(channel);
}

bool depthcb_update_scid(struct channel *channel,
			 const struct bitcoin_outpoint *outpoint,
			 const struct txlocator *loc)
{
	struct short_channel_id scid;

	/* What scid is this giving us? */
	if (!mk_short_channel_id(&scid,
				 loc->blkheight, loc->index,
				 outpoint->n)) {
		channel_fail_permanent(channel,
				       REASON_LOCAL,
				       "Invalid funding scid %u:%u:%u",
				       loc->blkheight, loc->index,
				       outpoint->n);
		return false;
	}

	channel_apply_scid(channel, outpoint, scid);
	return true;
}

static void handle_add_inflight(struct lightningd *ld,
				struct channel *channel,
				const u8 *msg)
{
	struct pubkey *remote_funding = tal(tmpctx, struct pubkey);
	struct bitcoin_outpoint outpoint;
	u32 feerate;
	struct amount_sat satoshis;
	s64 splice_amnt;
	struct wally_psbt *psbt;
	struct channel_inflight *inflight;
	bool i_am_initiator, force_sign_first, i_sent_sigs;

	if (!fromwire_channeld_add_inflight(tmpctx,
					    msg,
					    remote_funding,
					    &outpoint.txid,
					    &outpoint.n,
					    &feerate,
					    &satoshis,
					    &splice_amnt,
					    &psbt,
					    &i_am_initiator,
					    &force_sign_first,
					    &i_sent_sigs)) {
		channel_internal_error(channel,
				       "bad channel_add_inflight %s",
				       tal_hex(channel, msg));
		return;
	}

	/* An RBF that rebuilds a byte-identical splice tx reuses the
	 * funding txid.  Inserting a second inflight with the same
	 * (channel_id, funding_tx_id) violates the primary key, and
	 * the DB layer treats that as fatal and aborts the node.  A
	 * peer can force it by RBF-ing into a tx we already recorded.
	 * Fail the pending splice command and the channel instead. */
	if (channel_inflight_find(channel, &outpoint.txid)) {
		struct splice_command *cc;
		const char *txid;

		txid = fmt_bitcoin_txid(tmpctx, &outpoint.txid);
		cc = splice_command_for_chan(ld, channel);
		if (cc)
			was_pending(command_fail(cc->cmd, SPLICE_CHANNEL_ERROR,
						 "add_inflight: duplicate inflight"
						 " funding txid %s",
						 txid));
		channel_internal_error(channel,
				       "add_inflight: duplicate inflight funding"
				       " txid %s",
				       txid);
		return;
	}

	inflight = new_inflight(channel,
				remote_funding,
				&outpoint,
				feerate,
				satoshis,
				channel->our_funds,
				psbt,
				channel->lease_expiry,
				channel->lease_commit_sig,
				channel->lease_chan_max_msat,
				channel->lease_chan_max_ppt,
				0,
				AMOUNT_MSAT(0),
				AMOUNT_SAT(0),
				splice_amnt,
				i_am_initiator,
				force_sign_first,
				i_sent_sigs);

	log_debug(channel->log, "lightningd adding inflight with txid %s",
		  fmt_bitcoin_txid(tmpctx,
				   &inflight->funding->outpoint.txid));

	wallet_inflight_add(ld->wallet, inflight);

	/* A new splice means the peer has nothing earlier to retransmit. */
	if (channel_end_reserve_leniency(channel))
		wallet_channel_save(ld->wallet, channel);

	channel_watch_inflight_outs(ld, channel);

	subd_send_msg(channel->owner, take(towire_channeld_got_inflight(NULL)));
}

static void handle_update_inflight(struct lightningd *ld,
				   struct channel *channel,
				   const u8 *msg)
{
	struct channel_inflight *inflight;
	struct wally_psbt *psbt;
	struct bitcoin_txid txid;
	struct bitcoin_tx *last_tx;
	struct bitcoin_signature *last_sig, *htlc_sigs;
	struct short_channel_id *locked_scid;
	bool i_sent_sigs, saves_user_sigs;
	struct splice_command *cc;

	if (!fromwire_channeld_update_inflight(tmpctx, msg, &psbt, &last_tx,
					       &last_sig, &htlc_sigs,
					       &locked_scid, &i_sent_sigs,
					       &saves_user_sigs)) {
		channel_internal_error(channel,
				       "bad channel_add_inflight %s",
				       tal_hex(channel, msg));
		return;
	}

	psbt_txid(tmpctx, psbt, &txid, NULL);
	inflight = channel_inflight_find(channel, &txid);
	if (!inflight) {
		channel_internal_error(channel, "Unable to load inflight for"
				       " update_inflight txid %s",
				       fmt_bitcoin_txid(tmpctx, &txid));
		return;
	}

	if (!!last_tx != !!last_sig) {
		channel_internal_error(channel, "Must set last_tx and last_sig"
				       " together at the same time for"
				       " update_inflight txid %s",
				       fmt_bitcoin_txid(tmpctx, &txid));
		return;
	}

	if (last_tx) {
		tal_free(inflight->last_tx);
		inflight->last_tx = clone_bitcoin_tx(inflight, last_tx);
		/* Its HTLC outputs need their sigs too, should we ever
		 * close with it. */
		wallet_inflight_htlc_sigs_save(ld->wallet, channel->dbid,
					       &inflight->funding->outpoint,
					       htlc_sigs);
	}

	if (last_sig)
		inflight->last_sig = *last_sig;

	tal_free(inflight->locked_scid);
	inflight->locked_scid = tal_steal(inflight, locked_scid);
	if (inflight->i_sent_sigs && !i_sent_sigs)
		log_broken(channel->log, "channeld tried to clear i_sent_sigs");
	else
		inflight->i_sent_sigs = i_sent_sigs;

	tal_wally_start();
	if (wally_psbt_combine(inflight->funding_psbt, psbt) != WALLY_OK) {
		channel_internal_error(channel,
				       "Unable to combine PSBTs: %s, %s",
				       fmt_wally_psbt(tmpctx,
						      inflight->funding_psbt),
				       fmt_wally_psbt(tmpctx,
						      psbt));
		tal_wally_end(inflight->funding_psbt);
		return;
	}
	tal_wally_end(inflight->funding_psbt);

	psbt_finalize(inflight->funding_psbt);
	wallet_inflight_save(ld->wallet, inflight);

	/* channeld says when this saves the signatures splice_signed gave it
	 * (splice_initiator_user_signed()): a reconnect now resumes the
	 * splice and sends them.  The command then waits for the peer's
	 * signatures, connected or not, but not for ever: the bound starts
	 * now, and a reconnect doesn't restart it.  A splice_sigs_wait of 0
	 * means no bound, as before there was one.  The timer is cc's, so it
	 * goes when the command does, and it stops when the peer's signatures
	 * come (handle_splice_confirmed_signed()). */
	cc = splice_command_for_chan(ld, channel);
	if (cc && cc->signing && saves_user_sigs && !cc->sigs_saved) {
		cc->sigs_saved = true;
		cc->signed_txid = txid;
		if (ld->splice_sigs_wait)
			cc->sigs_timer = new_reltimer(ld->timers, cc,
						      time_from_sec(ld->splice_sigs_wait),
						      splice_sigs_timeout, cc);
	}

	channel_watch_inflight_outs(ld, channel);
}

static void channel_record_splice(struct channel *channel,
				  struct amount_msat orig_our_msats,
				  struct amount_sat orig_funding_sats,
				  struct bitcoin_outpoint *funding,
				  u32 blockheight,
				  const struct bitcoin_txid *txid,
				  const struct channel_inflight *inflight)
{
	struct chain_coin_mvt *mvt;
	u32 output_count;

	output_count = inflight->funding_psbt->num_outputs;
	mvt = new_coin_channel_close(tmpctx, channel, NULL,
				     txid,
				     funding,
				     blockheight,
				     orig_our_msats,
				     orig_funding_sats,
				     output_count,
				     /* is_splice = */true);
	wallet_save_chain_mvt(channel->peer->ld, mvt);
}

void channel_record_open(struct channel *channel, u32 blockheight, bool record_push)
{
	struct chain_coin_mvt *mvt;
	struct amount_msat start_balance;
	bool is_pushed = !amount_msat_is_zero(channel->push);
	bool is_leased = channel->lease_expiry > 0;

	/* If funds were pushed, add/sub them from the starting balance */
	if (channel->opener == LOCAL) {
		if (!amount_msat_add(&start_balance,
				     channel->our_msat, channel->push))
			fatal("Unable to add push_msat (%s) + our_msat (%s)",
			      fmt_amount_msat(tmpctx, channel->push),
			      fmt_amount_msat(tmpctx, channel->our_msat));
	} else {
		if (!amount_msat_sub(&start_balance,
				    channel->our_msat, channel->push))
			fatal("Unable to sub our_msat (%s) - push (%s)",
			      fmt_amount_msat(tmpctx, channel->our_msat),
			      fmt_amount_msat(tmpctx, channel->push));
	}

	/* If it's not in a block yet, send a proposal */
	if (blockheight > 0)
		mvt = new_coin_channel_open(tmpctx,
					    channel,
					    &channel->funding,
					    &channel->peer->id,
					    blockheight,
					    start_balance,
					    channel->funding_sats,
					    channel->opener == LOCAL,
					    is_leased);
	else
		mvt = new_coin_channel_open_proposed(tmpctx,
					    channel,
					    &channel->funding,
					    &channel->peer->id,
					    start_balance,
					    channel->funding_sats,
					    channel->opener == LOCAL,
					    is_leased);

	wallet_save_chain_mvt(channel->peer->ld, mvt);

	/* If we pushed sats, *now* record them */
	if (is_pushed && record_push)
		wallet_save_channel_mvt(channel->peer->ld,
				   new_coin_channel_push(tmpctx, channel,
							 channel->opener == REMOTE ? COIN_CREDIT : COIN_DEBIT,
							 channel->push,
							 is_leased
							 ? mk_mvt_tags(MVT_LEASE_FEE)
							 : mk_mvt_tags(MVT_PUSHED)));
}

void lockin_has_completed(struct channel *channel, bool record_push)
{
	struct lightningd *ld = channel->peer->ld;

	/* Fees might have changed (and we use IMMEDIATE once we're funded),
	 * so update now. */
	try_update_feerates(ld, channel);

	try_update_blockheight(ld, channel);

	/* Emit an event for the channel open (or channel proposal if blockheight
	 * is zero) */
	channel_record_open(channel,
			    channel->scid ?
			    short_channel_id_blocknum(*channel->scid) : 0,
			    record_push);
}

void lockin_complete(struct channel *channel,
		     enum channel_state expected_state)
{
	if (!channel->scid &&
	    (!channel->alias[REMOTE] || !channel->alias[LOCAL])) {
		log_debug(channel->log, "Attempted lockin, but neither scid "
					"nor aliases are set, ignoring");
		return;
	}

	/* We set this once they're locked in. */
	assert(channel->remote_channel_ready);

	/* We might have already started shutting down */
	if (channel->state != expected_state) {
		log_debug(channel->log, "Lockin complete, but state %s",
			  channel_state_name(channel));
		return;
	}

	channel_set_state(channel,
			  expected_state,
			  CHANNELD_NORMAL,
			  REASON_UNKNOWN,
			  "Lockin complete");

	lockin_has_completed(channel, true);
}

bool channel_on_channel_ready(struct channel *channel,
			      const struct pubkey *next_per_commitment_point,
			      const struct short_channel_id *remote_alias)
{
	if (channel->remote_channel_ready) {
		channel_internal_error(channel,
				       "channel_got_channel_ready twice");
		return false;
	}
	update_per_commit_point(channel, next_per_commitment_point);

	/* FIXME: we should apply this even if it changed! */
	if (channel->alias[REMOTE] == NULL) {
		channel->alias[REMOTE]
			= tal_dup_or_null(channel, struct short_channel_id,
					  remote_alias);
	}

	log_debug(channel->log, "Got channel_ready");
	channel->remote_channel_ready = true;

	return true;
}

static void handle_peer_splice_locked(struct channel *channel, const u8 *msg)
{
	struct amount_sat funding_sats, prev_funding_sats;
	struct amount_msat prev_our_msats;
	struct bitcoin_outpoint prev_funding_out;
	s64 splice_amnt;
	struct channel_inflight *inflight;
	struct bitcoin_txid locked_txid;
	u32 locked_blockheight;

	if (!fromwire_channeld_got_splice_locked(msg, &funding_sats,
						 &splice_amnt,
						 &locked_txid)) {
		channel_internal_error(channel,
				       "bad channel_got_funding_locked %s",
				       tal_hex(channel, msg));
		return;
	}

	inflight = channel_inflight_find(channel, &locked_txid);
	if (!inflight) {
		channel_internal_error(channel, "Unable to load inflight for"
				       " locked_txid %s",
				       fmt_bitcoin_txid(tmpctx, &locked_txid));
		return;
	}

	/* There's nothing left to lock */
	if (bitcoin_outpoint_eq(&channel->funding, &inflight->funding->outpoint)) {
		channel_internal_error(channel,
				       "splice_locked for current funding %s",
				       fmt_bitcoin_outpoint(tmpctx,
							    &channel->funding));
		return;
	}

	/* Stash prev funding data so we can log it after scid is updated
	 * (to get the blockheight) */
	prev_our_msats = channel->our_msat;
	prev_funding_sats = channel->funding_sats;
	prev_funding_out = channel->funding;

	/* The splice keeps the funding script, so the old watch would match
	 * the old funding tx again on a rescan or reorg.  Its lookup keys
	 * change below. */
	channel_unwatch_funding(channel->peer->ld, channel);
	update_channel_from_inflight(channel->peer->ld, channel, inflight, true);

	channel->our_msat.millisatoshis += splice_amnt * 1000; /* Raw: splicing */
	channel->msat_to_us_min.millisatoshis += splice_amnt * 1000; /* Raw: splicing */
	channel->msat_to_us_max.millisatoshis += splice_amnt * 1000; /* Raw: splicing */

	/* Remember that we got the lockin */
	wallet_channel_save(channel->peer->ld->wallet, channel);

	/* inflight is freed below, along with the rest. */
	locked_blockheight = short_channel_id_blocknum(*inflight->locked_scid);

	/* Update the scid and tell everyone, unless we're shutting down:
	 * gossip already has the channel dying under its scid (see
	 * channel_apply_scid). */
	if (!channel_state_closing(channel->state))
		change_scid(channel, *inflight->locked_scid);

	/* Now watch the new funding tx */
	channel_watch_funding(channel->peer->ld, channel);

	/* Log that funding output has been spent */
	channel_record_splice(channel,
			      prev_our_msats,
			      prev_funding_sats,
			      &prev_funding_out,
			      locked_blockheight,
			      &locked_txid,
			      inflight);

	/* The channel has everything it needs from the inflights now, so empty
	 * them out, including the successful one (and their watchers).  We must
	 * not keep that one: its last_tx is the commitment from the time of the
	 * lock, which is revoked by the next update, and anything walking the
	 * inflights (e.g. drop_to_chain) would use it. */
	log_debug(channel->log, "lightningd, splice_locked clearing inflights");
	wallet_channel_clear_inflights(channel->peer->ld->wallet, channel);

	/* The inflight spend watches are owned by the channel, not the
	 * inflights: rebuild them from the (now empty) list so the watch on
	 * what is now our funding outpoint does not linger alongside
	 * funding_spend_watch. */
	channel_watch_inflight_outs(channel->peer->ld, channel);

	/* A shutdown was waiting for this: stay in CHANNELD_SHUTTING_DOWN,
	 * but record the new funding like lockin_complete would. */
	if (channel->state == CHANNELD_SHUTTING_DOWN)
		channel_record_open(channel, locked_blockheight, true);
	else
		lockin_complete(channel, CHANNELD_AWAITING_SPLICE);

	/* If max-independent-secrets was reached while the splice was
	 * pending, the mutual close we held back can start now.  Start it
	 * before we reply: channeld, waiting for the reply, then handles the
	 * shutdown request before anything else the peer sends, such as a
	 * new splice, which it refuses.  The backstop, which can free the
	 * channel, waits until after the reply. */
	if (channel_type_has(channel->type, OPT_INDEPENDENT_SECRETS))
		start_independent_secrets_close(channel);

	/* channeld waits for this before it reads anything else from the
	 * peer. */
	if (channel->owner)
		subd_send_msg(channel->owner,
			      take(towire_channeld_got_splice_locked_reply(NULL)));

	if (channel_type_has(channel->type, OPT_INDEPENDENT_SECRETS))
		check_independent_secrets_cap(channel);
}

/* We were informed by channeld that channel is ready (reached mindepth) */
static void peer_got_channel_ready(struct channel *channel, const u8 *msg)
{
	struct pubkey next_per_commitment_point;
	struct short_channel_id *alias_remote;

	if (!fromwire_channeld_got_channel_ready(tmpctx,
		msg, &next_per_commitment_point, &alias_remote)) {
		channel_internal_error(channel,
				       "bad channel_got_channel_ready %s",
				       tal_hex(channel, msg));
		return;
	}

	if (!channel_on_channel_ready(channel,
				      &next_per_commitment_point,
				      alias_remote))
		return;

	/* Remember that we got the lockin */
	wallet_channel_save(channel->peer->ld->wallet, channel);

	if (channel->depth >= channel->minimum_depth)
		lockin_complete(channel, CHANNELD_AWAITING_LOCKIN);
}

static void peer_got_announcement(struct channel *channel, const u8 *msg)
{
	secp256k1_ecdsa_signature remote_ann_node_sig;
	secp256k1_ecdsa_signature remote_ann_bitcoin_sig;
	struct short_channel_id scid;

	if (!fromwire_channeld_got_announcement(msg,
						&scid,
						&remote_ann_node_sig,
						&remote_ann_bitcoin_sig)) {
		channel_internal_error(channel,
				       "bad channel_got_announcement %s",
				       tal_hex(tmpctx, msg));
		return;
	}

	channel_gossip_got_announcement_sigs(channel, scid,
					     &remote_ann_node_sig,
					     &remote_ann_bitcoin_sig);
}

static void peer_got_shutdown(struct channel *channel, const u8 *msg)
{
	u8 *scriptpubkey;
	struct lightningd *ld = channel->peer->ld;
	struct bitcoin_outpoint *wrong_funding;
	bool anysegwit = !chainparams->is_elements && feature_negotiated(ld->our_features,
                        channel->peer->their_features,
                        OPT_SHUTDOWN_ANYSEGWIT);
	bool anchors = feature_negotiated(ld->our_features,
					  channel->peer->their_features,
					  OPT_ANCHOR_OUTPUTS_DEPRECATED)
		|| feature_negotiated(ld->our_features,
				      channel->peer->their_features,
				      OPT_ANCHORS_ZERO_FEE_HTLC_TX);

	if (!fromwire_channeld_got_shutdown(channel, msg, &scriptpubkey,
					    &wrong_funding)) {
		channel_internal_error(channel, "bad channel_got_shutdown %s",
				       tal_hex(msg, msg));
		return;
	}

	/* BOLT #2:
	 * A receiving node:
	 *...
	 *   - if the `scriptpubkey` is not in one of the above forms:
	 *     - SHOULD send a `warning`.
	 */
	if (!valid_shutdown_scriptpubkey(scriptpubkey, anysegwit, !anchors, false)) {
		u8 *warning = towire_warningfmt(NULL,
						&channel->cid,
						"Bad shutdown scriptpubkey %s",
						tal_hex(tmpctx, scriptpubkey));

		/* Get connectd to send warning, and then allow reconnect. */
		subd_send_msg(ld->connectd,
			      take(towire_connectd_peer_send_msg(NULL,
								 &channel->peer->id,
								 channel->peer->connectd_counter,
								 warning)));
		subd_send_msg(ld->connectd,
			      take(towire_connectd_disconnect_peer(NULL,
								&channel->peer->id,
								channel->peer->connectd_counter)));
		channel_fail_transient(channel, true, "Bad shutdown scriptpubkey %s",
				       tal_hex(tmpctx, scriptpubkey));
		return;
	}

	/* FIXME: Add to spec that we must allow repeated shutdown! */
	tal_free(channel->shutdown_scriptpubkey[REMOTE]);
	channel->shutdown_scriptpubkey[REMOTE] = scriptpubkey;

	/* If we weren't already shutting down, we are now */
	if (channel->state != CHANNELD_SHUTTING_DOWN)
		channel_set_state(channel,
				  channel->state,
				  CHANNELD_SHUTTING_DOWN,
				  REASON_REMOTE,
				  "Peer closes channel");

	/* If we set it, that's what we want.  Otherwise use their preference.
	 * We can't have both, since only opener can set this! */
	if (!channel->shutdown_wrong_funding)
		channel->shutdown_wrong_funding = wrong_funding;

	/* We now watch the "wrong" funding, in case we spend it. */
	channel_watch_wrong_funding(ld, channel);

	/* TODO(cdecker) Selectively save updated fields to DB */
	wallet_channel_save(ld->wallet, channel);
}

static void peer_channeld_reestablished(struct channel *channel, const u8* msg)
{
	bool announcement_sigs_requested;
	if (!fromwire_channeld_reestablished(msg, &announcement_sigs_requested))
		channel_internal_error(channel,
				       "bad channeld_reestablished %s",
				       tal_hex(channel, msg));

	channel_gossip_channel_reestablished(channel, announcement_sigs_requested);
}

void channel_fallen_behind(struct channel *channel)
{
	channel->has_future_per_commitment_point = true;
	wallet_channel_save(channel->peer->ld->wallet, channel);
}

static void
channel_fail_fallen_behind(struct channel *channel, const u8 *msg)
{
	if (!fromwire_channeld_fail_fallen_behind(msg)) {
		channel_internal_error(channel,
				       "bad channel_fail_fallen_behind %s",
				       tal_hex(tmpctx, msg));
		return;
	}

        channel_fallen_behind(channel);
}

static void peer_start_closingd_after_shutdown(struct channel *channel,
					       const u8 *msg,
					       const int *fds)
{
	struct peer_fd *peer_fd;

	if (!fromwire_channeld_shutdown_complete(msg)) {
		channel_internal_error(channel, "bad shutdown_complete: %s",
				       tal_hex(msg, msg));
		return;
	}
	peer_fd = new_peer_fd_arr(msg, fds);

	/* No splice resumes once closingd has the channel. */
	channel_fail_splice_command(channel, "Channel is closing", false);

	/* This sets channel->owner, closes down channeld. */
	peer_start_closingd(channel, peer_fd);

	/* We might have reconnected, so already be here. */
	if (channel->state == CHANNELD_SHUTTING_DOWN)
		channel_set_state(channel,
				  CHANNELD_SHUTTING_DOWN,
				  CLOSINGD_SIGEXCHANGE,
				  REASON_UNKNOWN,
				  "Start closingd");
}

static void forget(struct channel *channel)
{
	struct command **forgets = tal_steal(tmpctx, channel->forgets);
	channel->forgets = tal_arr(channel, struct command *, 0);

	/* Forget the channel. */
	delete_channel(channel, false);

	for (size_t i = 0; i < tal_count(forgets); i++) {
		assert(!forgets[i]->json_stream);

		struct json_stream *response;
		response = json_stream_success(forgets[i]);
		json_add_string(response, "cancelled",
				"Channel open canceled by RPC(after"
				" fundchannel_complete)");
		was_pending(command_success(forgets[i], response));
	}

	tal_free(forgets);
}

static void handle_error_channel(struct channel *channel,
				 const u8 *msg)
{
	if (!fromwire_channeld_send_error_reply(msg)) {
		channel_internal_error(channel, "bad send_error_reply: %s",
				       tal_hex(tmpctx, msg));
		return;
	}

	forget(channel);
}

static void forget_channel(struct channel *channel, const char *why)
{
	channel->error = towire_errorfmt(channel, &channel->cid, "%s", why);

	/* If the peer is connected, we let them know. Otherwise
	 * we just directly remove the channel */
	if (channel->owner)
		subd_send_msg(channel->owner,
			      take(towire_channeld_send_error(NULL, why)));
	else
		forget(channel);
}

static void handle_channel_upgrade(struct channel *channel,
				   const u8 *msg)
{
	struct channel_type *newtype;

	if (!fromwire_channeld_upgraded(msg, msg, &newtype)) {
		channel_internal_error(channel, "bad handle_channel_upgrade: %s",
				       tal_hex(tmpctx, msg));
		return;
	}

	/* You can currently only upgrade to turn on option_static_remotekey:
	 * if they somehow thought anything else we need to close channel! */
	if (channel->static_remotekey_start[LOCAL] != 0x7FFFFFFFFFFFFFFFULL) {
		channel_internal_error(channel,
				       "channel_upgrade already static_remotekey? %s",
				       tal_hex(tmpctx, msg));
		return;
	}

	if (!channel_type_eq(newtype, channel_type_static_remotekey(tmpctx))) {
		channel_internal_error(channel,
				       "channel_upgrade must be static_remotekey, not %s",
				       fmt_featurebits(tmpctx, newtype->features));
		return;
	}

	tal_free(channel->type);
	channel->type = channel_type_dup(channel, newtype);
	channel->static_remotekey_start[LOCAL] = channel->next_index[LOCAL];
	channel->static_remotekey_start[REMOTE] = channel->next_index[REMOTE];
	log_debug(channel->log,
		  "option_static_remotekey enabled at %"PRIu64"/%"PRIu64,
		  channel->static_remotekey_start[LOCAL],
		  channel->static_remotekey_start[REMOTE]);

	wallet_channel_save(channel->peer->ld->wallet, channel);
}

static void handle_local_anchors(struct channel *channel, const u8 *msg)
{
	u64 remote_commitnum;
	struct local_anchor_info *anchors;

	if (!fromwire_channeld_local_anchor_info(msg, msg, &remote_commitnum,
						 &anchors)) {
		channel_internal_error(channel,
				       "bad channeld_local_anchor_info %s",
				       tal_hex(channel, msg));
		return;
	}

	/* Update all these anchors */
	for (size_t i = 0; i < tal_count(anchors); i++) {
		wallet_set_local_anchor(channel->peer->ld->wallet,
					channel->dbid,
					anchors + i,
					remote_commitnum);
	}
	/* Now safe to forget old ones */
	if (remote_commitnum > 2) {
		wallet_remove_local_anchors(channel->peer->ld->wallet,
					    channel->dbid,
					    remote_commitnum - 2);
	}
}

/* Channeld sends us this in response to a user's `stfu` request */
static void handle_confirmed_stfu(struct lightningd *ld,
				  struct channel *channel,
				  const u8 *msg)
{
	struct splice_command *cc;
	struct amount_msat available_funds;
	struct stfu_result *stfu_result;

	if (!fromwire_channeld_confirmed_stfu(msg,
					      &available_funds)) {
		channel_internal_error(channel,
				       "bad confirmed_stfu %s",
				       tal_hex(channel, msg));
		return;
	}

	cc = splice_command_for_chan(ld, channel);
	/* e.g. stfu_channels failed on another of its channels before this
	 * one got there.  Only a splice_init with skip_stfu will use this
	 * STFU: otherwise end it, as nothing else would until it times out.
	 * channeld reads any splice command we already sent it before this
	 * abort. */
	if (!cc || !cc->stfu_req_info) {
		log_unusual(channel->log, "confirmed_stfu for a command which"
			    " has gone: %s",
			    !cc ? "aborting it"
			    : cc->skip_stfu ? "a skip_stfu splice_init has the"
					      " channel"
			    : "a splice command without skip_stfu has the"
			      " channel, aborting it");
		if (!cc || !cc->skip_stfu)
			subd_send_msg(channel->owner,
				      take(towire_channeld_abort(NULL)));
		return;
	}

	for (size_t i = 0; i < tal_count(cc->stfu_req_info->channel_ids); i++) {
		if (channel_id_eq(cc->stfu_req_info->channel_ids[i],
				  &channel->cid)) {
			stfu_result = tal(cc->stfu_req_info->results, struct stfu_result);
			stfu_result->channel_id = channel->cid;
			stfu_result->available_funds = available_funds;

			tal_arr_expand(&cc->stfu_req_info->results,
				       stfu_result);
			tal_arr_remove(&cc->stfu_req_info->channel_ids, i);

			log_info(channel->log, "lightningd found channel_id in command and removed it");
			break;
		}
	}

	log_info(channel->log, "Finished processing confirmed stfu,"
		 " channel_id count: %zu, results count: %zu",
		 tal_count(cc->stfu_req_info->channel_ids),
		 tal_count(cc->stfu_req_info->results));

	/* Once we run out of pending stfu requests we return to user */
	if (tal_count(cc->stfu_req_info->channel_ids))
		return;

	struct json_stream *response = json_stream_success(cc->cmd);

	json_array_start(response, "channels");
	for (size_t i = 0; i < tal_count(cc->stfu_req_info->results); i++) {
		json_object_start(response, NULL);
		json_add_channel_id(response, "channel_id",
				    &cc->stfu_req_info->results[i]->channel_id);
		json_add_amount_msat(response, "available_msat",
				     cc->stfu_req_info->results[i]->available_funds);
		json_object_end(response);
	}
	json_array_end(response);

	was_pending(command_success(cc->cmd, response));
}

static unsigned channel_msg(struct subd *sd, const u8 *msg, const int *fds)
{
	enum channeld_wire t = fromwire_peektype(msg);

	switch (t) {
	case WIRE_CHANNELD_SENDING_COMMITSIG:
		peer_sending_commitsig(sd->channel, msg);
		break;
	case WIRE_CHANNELD_LOCAL_ANCHOR_INFO:
		handle_local_anchors(sd->channel, msg);
		break;
	case WIRE_CHANNELD_GOT_COMMITSIG:
		peer_got_commitsig(sd->channel, msg);
		break;
	case WIRE_CHANNELD_GOT_REVOKE:
		peer_got_revoke(sd->channel, msg);
		break;
	case WIRE_CHANNELD_GOT_CHANNEL_READY:
		peer_got_channel_ready(sd->channel, msg);
		break;
	case WIRE_CHANNELD_GOT_ANNOUNCEMENT:
		peer_got_announcement(sd->channel, msg);
		break;
	case WIRE_CHANNELD_GOT_SHUTDOWN:
		peer_got_shutdown(sd->channel, msg);
		break;
	case WIRE_CHANNELD_REESTABLISHED:
		peer_channeld_reestablished(sd->channel, msg);
		break;
	case WIRE_CHANNELD_SHUTDOWN_COMPLETE:
		/* We expect 1 fd. */
		if (!fds)
			return 1;
		peer_start_closingd_after_shutdown(sd->channel, msg, fds);
		break;
	case WIRE_CHANNELD_FAIL_FALLEN_BEHIND:
		channel_fail_fallen_behind(sd->channel, msg);
		break;
	case WIRE_CHANNELD_SEND_ERROR_REPLY:
		handle_error_channel(sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_CONFIRMED_INIT:
		handle_splice_confirmed_init(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_FEERATE_ERROR:
		handle_splice_feerate_error(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_FUNDING_ERROR:
		handle_splice_funding_error(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_ABORT:
		handle_splice_abort(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_STATE_ERROR:
		handle_splice_state_error(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_CONFIRMED_UPDATE:
		handle_splice_confirmed_update(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_LOOKUP_TX:
		handle_splice_lookup_tx(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_CONFIRMED_SIGNED:
		handle_splice_confirmed_signed(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_SPLICE_SENDING_SIGS:
		handle_splice_sending_sigs(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_ADD_INFLIGHT:
		handle_add_inflight(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_UPDATE_INFLIGHT:
		handle_update_inflight(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_GOT_SPLICE_LOCKED:
		handle_peer_splice_locked(sd->channel, msg);
		break;
	case WIRE_CHANNELD_CONFIRMED_STFU:
		handle_confirmed_stfu(sd->ld, sd->channel, msg);
		break;
	case WIRE_CHANNELD_UPGRADED:
		handle_channel_upgrade(sd->channel, msg);
		break;
	/* And we never get these from channeld. */
	case WIRE_CHANNELD_INIT:
	case WIRE_CHANNELD_FUNDING_DEPTH:
	case WIRE_CHANNELD_OFFER_HTLC:
	case WIRE_CHANNELD_FULFILL_HTLC:
	case WIRE_CHANNELD_FAIL_HTLC:
	case WIRE_CHANNELD_GOT_COMMITSIG_REPLY:
	case WIRE_CHANNELD_GOT_REVOKE_REPLY:
	case WIRE_CHANNELD_GOT_SPLICE_LOCKED_REPLY:
	case WIRE_CHANNELD_SENDING_COMMITSIG_REPLY:
	case WIRE_CHANNELD_SEND_SHUTDOWN:
	case WIRE_CHANNELD_DEV_REENABLE_COMMIT:
	case WIRE_CHANNELD_FEERATES:
	case WIRE_CHANNELD_BLOCKHEIGHT:
	case WIRE_CHANNELD_DEV_MEMLEAK:
	case WIRE_CHANNELD_DEV_QUIESCE:
	case WIRE_CHANNELD_GOT_INFLIGHT:
	case WIRE_CHANNELD_SPLICE_SENDING_SIGS_REPLY:
	case WIRE_CHANNELD_DEV_PEER_SHACHAIN:
		/* Replies go to requests. */
	case WIRE_CHANNELD_OFFER_HTLC_REPLY:
	case WIRE_CHANNELD_DEV_REENABLE_COMMIT_REPLY:
	case WIRE_CHANNELD_DEV_MEMLEAK_REPLY:
	case WIRE_CHANNELD_SEND_ERROR:
	case WIRE_CHANNELD_SPLICE_INIT:
	case WIRE_CHANNELD_SPLICE_UPDATE:
	case WIRE_CHANNELD_SPLICE_LOOKUP_TX_RESULT:
	case WIRE_CHANNELD_SPLICE_SIGNED:
	case WIRE_CHANNELD_STFU:
	case WIRE_CHANNELD_DEV_QUIESCE_REPLY:
	case WIRE_CHANNELD_ABORT:
		break;
	}

	return 0;
}

/* If we get a disconnecting warning or error during a splice command, let
 * the user know out of an abundance of politeness, unless channeld has
 * saved splice_signed's signatures: a reconnect then resumes the splice,
 * and our broadcast answers the command.  Any other case channeld exits
 * in fails it in channel_err() or channel_fail_perm(), which `channel_errmsg`
 * ends in.  After, we forward the event onto the standard `channel_errmsg`. */
static void channel_control_errmsg(struct channel *channel,
				   struct peer_fd *peer_fd,
				   const char *desc,
				   const u8 *err_for_them,
				   bool disconnect,
				   bool warning)
{
	struct lightningd *ld = channel->peer->ld;
	struct splice_command *cc = splice_command_for_chan(ld, channel);
	/* A warning leaves the channel to reconnect; an error doesn't. */
	if (cc && disconnect && !cc->sigs_saved)
		splice_command_fail_unsaved(cc, desc, warning);

	channel_errmsg(channel, peer_fd, desc, err_for_them, disconnect, warning);
}

void channel_fail_splice_command(struct channel *channel, const char *why,
				 bool resumable)
{
	struct lightningd *ld = channel->peer->ld;
	struct splice_command *cc;

	cc = splice_command_for_chan(ld, channel);
	if (!cc)
		return;

	if (!cc->sigs_saved) {
		splice_command_fail_unsaved(cc, why, resumable);
		return;
	}

	/* No reconnect resumes this splice, but the peer may hold our
	 * signatures already. */
	if (!resumable) {
		splice_signed_fail_saved(cc, why, NULL, NULL);
		return;
	}

	/* A reconnect resumes the splice, and our broadcast (or the splice
	 * on chain) answers the command, within splice_sigs_wait. */
}

bool peer_start_channeld(struct channel *channel,
			 struct peer_fd *peer_fd,
			 const u8 *fwd_msg,
			 bool reconnected)
{
	u8 *initmsg;
	int hsmfd;
	const struct existing_htlc **htlcs;
	struct short_channel_id scid;
	u64 num_revocations;
	struct lightningd *ld = channel->peer->ld;
	const struct config *cfg = &ld->config;
	struct secret last_remote_per_commit_secret;
	struct penalty_base *pbases;
	u32 feerate_splice, min_feerate, max_feerate, our_max_feerate;
	u32 curr_blockheight;
	bool ignore_fee_limits;
	struct channel_inflight *inflight;
	struct inflight **inflights;
	struct bitcoin_txid txid;
	struct channel_config our_config, their_config;

	hsmfd = hsm_get_client_fd(ld, &channel->peer->id,
				  channel->dbid,
				  HSM_PERM_ECDH
				  | HSM_PERM_COMMITMENT_POINT
				  | HSM_PERM_SIGN_REMOTE_TX
				  | HSM_PERM_SIGN_ONCHAIN_TX
				  | HSM_PERM_SIGN_SPLICE_TX
				  | HSM_PERM_LOCK_OUTPOINT);
	if (hsmfd < 0) {
		log_broken(channel->log, "Could not get hsm fd: %s",
			   strerror(errno));
		force_peer_disconnect(ld, channel->peer,
				      "Failed to get hsm fd");
		return false;
	}

	/* At this point, we can forward via alias scid, at least. */
	tell_connectd_scid(ld, *channel->alias[LOCAL], &channel->peer->id);

	channel_set_owner(channel,
			  new_channel_subd(channel, ld,
					   "lightning_channeld",
					   channel,
					   &channel->peer->id,
					   channel->log, true,
					   channeld_wire_name,
					   channel_msg,
					   channel_control_errmsg,
					   channel_set_billboard,
					   take(&peer_fd->fd),
					   take(&hsmfd), NULL));

	if (!channel->owner) {
		log_broken(channel->log, "Could not subdaemon channel: %s",
			   strerror(errno));
		force_peer_disconnect(ld, channel->peer,
				      "Failed to create channeld");
		return false;
	}

	htlcs = peer_htlcs(tmpctx, channel);

	if (channel->scid) {
		scid = *channel->scid;
		log_debug(channel->log, "Already have funding locked in");
	} else {
		memset(&scid, 0, sizeof(scid));
	}

	num_revocations = channel_their_revocations(channel);

	/* channel_their_last_secret() gives all zeroes before the first
	 * revocation, as BOLT #2 asks for `your_last_per_commitment_secret`. */
	if (!channel_their_last_secret(channel,
				       &last_remote_per_commit_secret)) {
		channel_fail_permanent(channel,
				       REASON_LOCAL,
				       "Could not get revocation secret %"PRIu64,
				       num_revocations-1);
		return false;
	}

	/* Warn once. */
	if (channel->ignore_fee_limits || ld->config.ignore_fee_limits)
		log_unusual(channel->log, "Ignoring fee limits!");

	pbases = wallet_penalty_base_load_for_channel(
	    tmpctx, channel->peer->ld->wallet, channel->dbid);

	struct ext_key final_ext_key;
	if (bip32_key_from_parent(
		    ld->bip32_base,
		    channel->final_key_idx,
		    BIP32_FLAG_KEY_PUBLIC,
		    &final_ext_key) != WALLY_OK) {
		channel_internal_error(channel,
				       "Could not derive final_ext_key %"PRIu64,
				       channel->final_key_idx);
		return false;
	}

	/* For anchors, we just need the commitment tx to relay. */
	if (channel_type_has_anchors(channel->type))
		min_feerate = get_feerate_floor(ld->topology);
	else
		min_feerate = feerate_min(ld, NULL);
	/* max_feerate is what we'll tolerate from them, our_max_feerate what
	 * we're prepared to pay ourselves. */
	max_feerate = feerate_max(ld, NULL);
	our_max_feerate = our_feerate_max(ld, NULL);

	/* channeld applies this: the bounds above stay honest on the wire. */
	ignore_fee_limits = channel->ignore_fee_limits
		|| ld->config.ignore_fee_limits;

	/* Make sure we don't go backsards on blockheights */
	curr_blockheight = get_block_height(ld->topology);
	if (curr_blockheight < get_blockheight(channel->blockheight_states,
					       channel->opener, LOCAL)) {

		u32 last_height = get_blockheight(channel->blockheight_states,
						  channel->opener, LOCAL);

		log_debug(channel->log,
			  "current blockheight is (%d),"
			  " last saved (%d). setting to last saved. %s",
			  curr_blockheight,
			  last_height,
			  !topology_synced(ld->topology) ? "(not synced)" : "");

		curr_blockheight = last_height;
	}

	inflights = tal_arr(tmpctx, struct inflight *, 0);
	list_for_each(&channel->inflights, inflight, list) {
		struct inflight *infcopy;

		if (inflight->splice_locked_memonly)
			continue;

		if (!inflight->funding->splice_remote_funding) {
			send_backtrace("Inflight has no splice_remote_funding?!");
			continue;
		}

		infcopy = tal(inflights, struct inflight);

		infcopy->remote_funding = *inflight->funding->splice_remote_funding;
		infcopy->outpoint = inflight->funding->outpoint;
		infcopy->amnt = inflight->funding->total_funds;
		infcopy->remote_tx_sigs = inflight->remote_tx_sigs;
		infcopy->splice_amnt = inflight->funding->splice_amnt;
		infcopy->last_tx = tal_dup_or_null(infcopy, struct bitcoin_tx, inflight->last_tx);
		infcopy->last_sig = inflight->last_sig;
		infcopy->i_am_initiator = inflight->i_am_initiator;
		infcopy->force_sign_first = inflight->force_sign_first;
		infcopy->locked_scid = tal_dup_or_null(infcopy, struct short_channel_id, inflight->locked_scid);
		infcopy->i_sent_sigs = inflight->i_sent_sigs;
		infcopy->feerate = inflight->funding->feerate;

		tal_wally_start();
		wally_psbt_clone_alloc(inflight->funding_psbt, 0, &infcopy->psbt);
		tal_wally_end_onto(infcopy, infcopy->psbt, struct wally_psbt);

		tal_arr_expand(&inflights, infcopy);
	}

	feerate_splice = splice_feerate(ld->topology, ld);

	/* A splice's reserves take effect when channeld starts for the next
	 * connection, which a restart after tx_abort is not. */
	our_config = channel->our_config;
	their_config = channel->channel_info.their_config;
	if (reconnected) {
		channel->earlier_reserves_floor = false;
		/* Limit: a second splice locking on the switch connection keeps
		 * one earlier set, so a peer two splices behind can be refused. */
		if (channel->pre_splice_reserves) {
			tal_free(channel->earlier_reserves);
			channel->earlier_reserves = channel->pre_splice_reserves;
			channel->pre_splice_reserves = NULL;
			channel->earlier_reserves_floor = true;
			wallet_channel_save(ld->wallet, channel);
		}
	} else if (channel->pre_splice_reserves) {
		our_config.channel_reserve = channel->pre_splice_reserves[LOCAL];
		their_config.channel_reserve = channel->pre_splice_reserves[REMOTE];
	}

	initmsg = towire_channeld_init(tmpctx,
				       chainparams,
				       ld->our_features,
				       /* Capabilities arg needs to be a tal array */
				       ld->hsm_capabilities,
				       &channel->cid,
				       &channel->funding,
				       channel->funding_sats,
				       channel->minimum_depth,
				       curr_blockheight,
				       channel->blockheight_states,
				       channel->lease_expiry,
				       &our_config,
				       &their_config,
				       channel->earlier_reserves,
				       channel->earlier_reserves_floor,
				       channel->fee_states,
				       feerate_splice,
				       min_feerate,
				       max_feerate,
				       our_max_feerate,
				       ignore_fee_limits,
				       penalty_feerate(ld->topology),
				       opening_feerate(ld->topology),
				       &channel->last_sig,
				       &channel->channel_info.remote_fundingkey,
				       &channel->channel_info.theirbase,
				       &channel->channel_info.remote_per_commit,
				       &channel->channel_info.old_remote_per_commit,
				       channel->opener,
				       channel->our_msat,
				       &channel->local_basepoints,
				       &channel->local_funding_pubkey,
				       cfg->commit_time_ms,
				       channel->last_was_revoke,
				       channel->last_sent_commit,
				       channel->next_index[LOCAL],
				       channel->next_index[REMOTE],
				       num_revocations,
				       channel->next_htlc_id,
				       channel->next_their_htlc_id,
				       htlcs,
				       channel->scid != NULL,
				       channel->remote_channel_ready,
				       scid,
				       reconnected,
				       /* Anything that indicates we are or have
					* shut down */
				       channel_state_closing(channel->state),
				       channel->shutdown_scriptpubkey[REMOTE] != NULL,
				       channel->final_key_idx,
				       &final_ext_key,
				       channel->shutdown_scriptpubkey[LOCAL],
				       channel->channel_flags,
				       fwd_msg,
				       &last_remote_per_commit_secret,
				       channel->peer->their_features,
				       channel->remote_upfront_shutdown_script,
				       channel->type,
				       ld->dev_disable_commit == -1
					     ? NULL
					     : (u32 *)&ld->dev_disable_commit,
				       ld->dev_splice_corrupt_shared_sig,
				       ld->dev_splice_corrupt_input_witness,
				       ld->dev_splice_sign_second,
				       ld->dev_splice_sign_first,
				       pbases,
				       cast_const2(const struct inflight **,
						   inflights),
				       *channel->alias[LOCAL],
				       ld->dev_splice_abort_at_tx_complete,
				       ld->dev_splice_warn_instead_of_sigs,
				       ld->dev_delay_confirmed_stfu,
				       ld->dev_shutdown_during_splice,
				       ld->dev_splice_ack_contribution);

	/* We don't expect a response: we are triggered by funding_depth_cb. */
	subd_send_msg(channel->owner, take(initmsg));

	/* On restart, feerate and blockheight
	 * might not be what we expect: adjust now. */
	if (channel->opener == LOCAL) {
		try_update_feerates(ld, channel);
		try_update_blockheight(ld, channel);
	}

	/* "Reestablished" if we've just opened. */
	if (!reconnected)
		channel_gossip_channel_reestablished(channel, false);

	/* FIXME: DTODO: Use a pointer to a txid instead of zero'ing one out. */
	memset(&txid, 0, sizeof(txid));

	/* Artificial confirmation event for zeroconf */
	subd_send_msg(channel->owner,
		      take(towire_channeld_funding_depth(
			   NULL, channel->scid, 0, false,
			   &txid)));
	return true;
}

/* Actually send the depth message to channeld */
void channeld_tell_depth(struct channel *channel,
			 const struct bitcoin_txid *txid,
			 u32 depth)
{
	if (!channel->owner) {
		log_debug(channel->log,
			  "Funding tx %s confirmed, but peer disconnected",
			  fmt_bitcoin_txid(tmpctx, txid));
		return;
	}

	log_debug(channel->log,
		  "Sending towire_channeld_funding_depth with channel state %s",
		  channel_state_str(channel->state));

	subd_send_msg(channel->owner,
		      take(towire_channeld_funding_depth(
			  NULL, channel->scid, depth,
			  false, txid)));
}

/* Check if we are the fundee of this channel, the channel
 * funding transaction is still not yet seen onchain, and
 * it has been too long since the channel was first opened.
 * If so, we should forget the channel. */
static bool
is_fundee_should_forget(struct lightningd *ld,
			struct channel *channel)
{
	u32 block_height = get_block_height(ld->topology);
	/* 2016 by default */
	u32 max_funding_unconfirmed = ld->dev_max_funding_unconfirmed;

	/* Only applies if we are fundee. */
	if (channel->opener == LOCAL)
		return false;

	/* Does not apply if we already saw the funding tx. */
	if (channel->scid)
		return false;

	/* Not even reached previous starting blocknum.
	 * (e.g. if --rescan option is used) */
	if (block_height < channel->first_blocknum)
		return false;

	/* Timeout in blocks not yet reached. */
	if (block_height - channel->first_blocknum < max_funding_unconfirmed)
		return false;

	/* If we've got funds in the channel initially, don't forget it */
	if (!amount_sat_is_zero(channel->our_funds))
		return false;

	/* If we ever had a stake in the channel, don't forget it. */
	if (!amount_msat_is_zero(channel->msat_to_us_max))
		return false;

	/* A channel with committed HTLCs is not safe to forget, even if a
	 * buggy peer managed to add them before the funding transaction was
	 * confirmed. */
	if (channel_has_htlc_out(channel) || channel_has_htlc_in(channel))
		return false;

	/* Ah forget it! */
	return true;
}

/* We want in ascending order, so oldest channels first */
static int cmp_channel_start(struct channel *const *a, struct channel *const *b, void *unused)
{
	if ((*a)->first_blocknum < (*b)->first_blocknum)
		return -1;
	else if ((*a)->first_blocknum > (*b)->first_blocknum)
		return 1;
	return 0;
}

/* Notify all channels of new blocks. */
void channel_notify_new_block(struct lightningd *ld)
{
	struct peer *peer;
	struct channel *channel;
	struct channel **to_forget = tal_arr(tmpctx, struct channel *, 0);
	size_t i;
	struct peer_node_id_map_iter it;

	/* BOLT #2:
	 *
	 * A non-funding node (fundee):
	 *   - SHOULD forget the channel if it does not see the
	 * correct funding transaction after a timeout of 2016 blocks.
	 */

	/* But we give some latitude!  Boltz reported that after a months-long
	 * fee spike, they had some failed opens when the tx finally got mined.
	 * They're individually cheap, keep the latest 100. */
	size_t forgettable_channels_to_keep = 100;

	/* For testing */
	if (ld->dev_max_funding_unconfirmed != 2016)
		forgettable_channels_to_keep = 1;

	/* FIXME: keep separate block-aware channel structure instead? */
	for (peer = peer_node_id_map_first(ld->peers, &it);
	     peer;
	     peer = peer_node_id_map_next(ld->peers, &it)) {
		list_for_each(&peer->channels, channel, list) {
			if (channel_state_uncommitted(channel->state))
				continue;
			if (is_fundee_should_forget(ld, channel))
				tal_arr_expand(&to_forget, channel);

			/* Let channels know about new blocks,
			 * required for lease updates */
			try_update_blockheight(ld, channel);
		}
	}

	/* Need to forget in a separate loop, else the above
	 * nested loops may crash due to the last channel of
	 * a peer also deleting the peer, making the inner
	 * loop crash.
	 * list_for_each_safe does not work because it is not
	 * just the freeing of the channel that occurs, but the
	 * potential destruction of the peer that invalidates
	 * memory the inner loop is accessing. */
	if (tal_count(to_forget) < forgettable_channels_to_keep)
		return;

	asort(to_forget, tal_count(to_forget), cmp_channel_start, NULL);
	for (i = 0; i + forgettable_channels_to_keep < tal_count(to_forget); ++i) {
		channel = to_forget[i];
		/* Report it first. */
		log_unusual(channel->log,
			    "Forgetting channel: "
			    "It has been %"PRIu32" blocks without the "
			    "funding transaction %s getting deeply "
			    "confirmed. "
			    "We are fundee and can forget channel without "
			    "loss of funds.",
			    get_block_height(ld->topology) - channel->first_blocknum,
			    fmt_bitcoin_txid(tmpctx, &channel->funding.txid));
		/* FIXME: Send an error packet for this case! */
		/* And forget it. COMPLETELY. */
		delete_channel(channel, true);
	}
}

/* Since this could vanish while we're checking with bitcoind, we need to save
 * the details and re-lookup.
 *
 * channel_id *should* be unique, but it can be set by the counterparty, so
 * we cannot rely on that! */
struct channel_to_cancel {
	struct node_id peer;
	struct channel_id cid;
};

static void process_check_funding_broadcast(struct bitcoind *bitcoind,
					    const struct bitcoin_tx_output *txout,
					    void *arg)
{
	struct channel_to_cancel *cc = arg;
	struct peer *peer;
	struct channel *cancel;

	/* Peer could have errored out while we were waiting */
	peer = peer_by_id(bitcoind->ld, &cc->peer);
	if (!peer)
		goto cleanup;
	cancel = find_channel_by_id(peer, &cc->cid);
	if (!cancel)
		goto cleanup;

	if (txout != NULL) {
		for (size_t i = 0; i < tal_count(cancel->forgets); i++)
			was_pending(command_fail(cancel->forgets[i],
				    FUNDING_CANCEL_NOT_SAFE,
				    "The funding transaction has been broadcast, "
				    "please consider `close` or `dev-fail`! "));
		tal_free(cancel->forgets);
		cancel->forgets = tal_arr(cancel, struct command *, 0);
		goto cleanup;
	}

	char *error_reason = "Cancel channel by our RPC "
			     "command before funding "
			     "transaction broadcast.";
	forget_channel(cancel, error_reason);

cleanup:
	tal_free(cc);
	return;
}

struct command_result *cancel_channel_before_broadcast(struct command *cmd,
						       struct peer *peer)
{
	struct channel *cancel_channel;
	struct channel_to_cancel *cc = tal(cmd, struct channel_to_cancel);
	struct channel *channel;

	cc->peer = peer->id;
	cancel_channel = NULL;
	list_for_each(&peer->channels, channel, list) {
		/* After `fundchannel_complete`, channel is in
		 * `CHANNELD_AWAITING_LOCKIN` state.
		 *
		 * TODO: This assumes only one channel at a time
		 * can be in this state, which is true at the
		 * time of this writing, but may change *if* we
		 * ever implement multiple channels per peer.
		 */
		if (channel->state != CHANNELD_AWAITING_LOCKIN)
			continue;
		cancel_channel = channel;
		break;
	}
	if (!cancel_channel)
		return command_fail(cmd, FUNDING_NOTHING_TO_CANCEL,
				    "No channels being opened or "
				    "awaiting lock-in for "
				    "peer_id %s",
				    fmt_node_id(tmpctx, &peer->id));
	cc->cid = cancel_channel->cid;

	if (cancel_channel->opener == REMOTE)
		return command_fail(cmd, FUNDING_CANCEL_NOT_SAFE,
				    "Cannot cancel channel that was "
				    "initiated by peer");

	/* Check if we broadcast the transaction. (We store the transaction
	 * type into DB before broadcast). */
	if (wallet_transaction_get(tmpctx, cmd->ld->wallet,
				   &cancel_channel->funding.txid))
		return command_fail(cmd, FUNDING_CANCEL_NOT_SAFE,
				    "Has the funding transaction been"
				    " broadcast? Please use `close` or"
				    " `dev-fail` instead.");

	if (channel_has_htlc_out(cancel_channel) ||
	    channel_has_htlc_in(cancel_channel)) {
		return command_fail(cmd, FUNDING_CANCEL_NOT_SAFE,
				    "This channel has HTLCs attached and it"
				    " is not safe to cancel. Has the funding"
				    " transaction been broadcast? Please use"
				    " `close` or `dev-fail` instead.");
	}

	tal_arr_expand(&cancel_channel->forgets, cmd);
	/* Now, cmd will be ended by forget() or process_check_funding_broadcast(),
	 * but in the shutdown case it might be freed first and those crash.  So instead
	 * we make it a child if forgets so it will stay around at least that long! */
	tal_steal(cancel_channel->forgets, cmd);

	/* Check if the transaction is onchain. */
	/* Note: The above check and this check can't completely ensure that
	 * the funding transaction isn't broadcast. We can't know if the funding
	 * is broadcast by external wallet and the transaction hasn't
	 * been onchain. */
	bitcoind_getutxout(cc, cmd->ld->topology->bitcoind,
			   &cancel_channel->funding,
			   process_check_funding_broadcast,
			   /* Freed by callback */
			   tal_steal(NULL, cc));
	return command_still_pending(cmd);
}

/* Fails unless channeld runs @channel. */
static struct command_result *splice_owner_check(struct command *cmd,
						 const struct channel *channel)
{
	if (!channel->owner)
		return command_fail(cmd, SPLICE_WRONG_OWNER,
				    "Channel is disconnected");

	if (!streq(channel->owner->name, "channeld"))
		return command_fail(cmd,
				    SPLICE_WRONG_OWNER,
				    "Channel hasn't finished connecting or in "
				    "abnormal owner state %s",
				    channel->owner->name);
	return NULL;
}

/* Without @need_owner, the caller checks the owner itself
 * (splice_owner_check()). */
static struct command_result *channel_for_splice(struct command *cmd,
						 struct channel_id *cid,
						 struct channel **channel,
						 bool shutting_down_ok,
						 bool need_owner)
{
	struct command_result *result;

	*channel = channel_by_cid(cmd->ld, cid);
	if (!*channel)
		return command_fail(cmd, SPLICE_UNKNOWN_CHANNEL,
				    "Unknown channel %s",
				    fmt_channel_id(tmpctx, cid));

	if (!feature_negotiated(cmd->ld->our_features,
			        (*channel)->peer->their_features,
				OPT_SPLICE))
		return command_fail(cmd, SPLICE_NOT_SUPPORTED,
				    "Peer does not support splicing");

	if (need_owner) {
		result = splice_owner_check(cmd, *channel);
		if (result)
			return result;
	}

	if ((*channel)->state != CHANNELD_NORMAL
		&& (*channel)->state != CHANNELD_AWAITING_SPLICE
		&& !(shutting_down_ok
		     && (*channel)->state == CHANNELD_SHUTTING_DOWN))
		return command_fail(cmd,
				    SPLICE_INVALID_CHANNEL_STATE,
				    "Channel needs to be in normal%s or"
				    " awaiting splice state but is in state %s",
				    shutting_down_ok ? ", shutting down" : "",
				    channel_state_name(*channel));

	return NULL;
}

static struct command_result *param_channel_for_splice(struct command *cmd,
						       const char *name,
						       const char *buffer,
						       const jsmntok_t *tok,
						       struct channel **channel)
{
	struct command_result *result;
	struct channel_id *cid;

	result = param_channel_id(cmd, name, buffer, tok, &cid);

	if (result != NULL)
		return result;

	return channel_for_splice(cmd, cid, channel, false, true);
}

/* A close waits for a splice whose commitments are exchanged, so it must
 * still be possible to sign it. */
static struct command_result *param_channel_for_splice_signed(struct command *cmd,
							      const char *name,
							      const char *buffer,
							      const jsmntok_t *tok,
							      struct channel **channel)
{
	struct command_result *result;
	struct channel_id *cid;

	result = param_channel_id(cmd, name, buffer, tok, &cid);
	if (result != NULL)
		return result;

	/* single_splice_signed() checks the owner: disconnected, the splice
	 * may still confirm. */
	return channel_for_splice(cmd, cid, channel, true, false);
}

static void destroy_splice_command(struct splice_command *cc)
{
	list_del(&cc->list);
}

/* BOLT-splice #2:
 * The sending node:
 *...
 *   - If it follows the BLAKE2b proof of work rules:
 *     - MUST NOT add an input spending a coinbase output.
 */
static bool splice_psbt_adds_coinbase(const struct lightningd *ld,
				      const struct channel *channel,
				      const struct wally_psbt *psbt)
{
	if (chainparams->is_elements || ld->dev_splice_coinbase_input)
		return false;

	/* channeld aborts when the peer adds one, so any here is ours. */
	for (size_t i = 0; i < psbt->num_inputs; i++) {
		const struct wally_psbt_input *in = &psbt->inputs[i];
		struct bitcoin_outpoint outpoint;
		size_t is_coinbase;

		wally_psbt_input_get_outpoint(in, &outpoint);
		if (bitcoin_outpoint_eq(&outpoint, &channel->funding))
			continue;
		if (in->utxo
		    && wally_tx_is_coinbase(in->utxo, &is_coinbase) == WALLY_OK
		    && is_coinbase)
			return true;
	}
	return false;
}

static struct command_result *json_splice_init(struct command *cmd,
					       const char *buffer,
					       const jsmntok_t *obj UNNEEDED,
					       const jsmntok_t *params)
{
	struct channel *channel;
	struct splice_command *cc;
	struct wally_psbt *initialpsbt;
	s64 *relative_amount;
	u32 *feerate_per_kw;
	bool *force_feerate, *skip_stfu, explicit_feerate = false;
	u8 *msg;

	if (!param_check(cmd, buffer, params,
			 p_req("channel_id", param_channel_for_splice, &channel),
			 p_req("relative_amount", param_s64, &relative_amount),
			 p_opt("initialpsbt", param_psbt, &initialpsbt),
			 p_opt("feerate_per_kw", param_feerate, &feerate_per_kw),
			 p_opt_def("force_feerate", param_bool, &force_feerate, false),
			 p_opt_def("skip_stfu", param_bool, &skip_stfu, false),
			 NULL))
		return command_param_failed();

	if (splice_command_for_chan(cmd->ld, channel))
		return command_fail(cmd,
				    SPLICE_BUSY_ERROR,
				    "Currently waiting on previous splice"
				    " command to finish.");

	/* A splice co-signs the old funding output without the unified hash
	 * on such a channel, so its new funding output would be valid for a
	 * node that has not upgraded as well. */
	if (!chainparams->is_elements
	    && !channel_type_has(channel->type, OPT_UNIFIED_SIGS)
	    && !cmd->ld->dev_splice_without_unified_sigs)
		return command_fail(cmd,
				    SPLICE_INVALID_CHANNEL_STATE,
				    "Channel does not use option_unified_sigs:"
				    " close it and open a new one instead of"
				    " splicing");

	if (!feerate_per_kw) {
		feerate_per_kw = tal(cmd, u32);
		*feerate_per_kw = splice_feerate(cmd->ld->topology, cmd->ld);
	} else
		explicit_feerate = true;

	/* BOLT #2:
	 * The sender:
	 *   - MUST set `feerate` greater than or equal to 25/24 times the
	 *     `feerate` of the previously constructed transaction, rounded
	 *     down.
	 */
	/* As listpeerchannels' next_feerate, which the splice plugin uses */
	if (channel_has_pending_inflights(channel)) {
		u32 last_feerate = channel_last_funding_feerate(channel);
		u32 next_feerate_min;

		if (!next_funding_feerate(last_feerate, &next_feerate_min))
			return command_fail(cmd, JSONRPC2_INVALID_PARAMS,
					    "Can't calculate the next feerate:"
					    " the last splice feerate recorded"
					    " for this channel (%u) is out of"
					    " range",
					    last_feerate);
		/* As channeld would refuse it, but say why */
		if (!*force_feerate
		    && !channel->ignore_fee_limits
		    && !cmd->ld->config.ignore_fee_limits
		    && !cmd->ld->dev_splice_rbf_any_feerate
		    && next_feerate_min > our_feerate_max(cmd->ld, NULL))
			return command_fail(cmd, JSONRPC2_INVALID_PARAMS,
					    "Replacing the pending splice needs"
					    " a feerate of at least %u perkw"
					    " (25/24 of the last, %u), more"
					    " than we'll pay (%u): set"
					    " force_feerate to pay it anyway",
					    next_feerate_min, last_feerate,
					    our_feerate_max(cmd->ld, NULL));
		if (*feerate_per_kw < next_feerate_min
		    && !cmd->ld->dev_splice_rbf_any_feerate) {
			if (explicit_feerate)
				return command_fail(cmd,
						    JSONRPC2_INVALID_PARAMS,
						    "This replaces a pending"
						    " splice, so the feerate"
						    " must be at least %u perkw"
						    " (25/24 of the last, %u):"
						    " you proposed %u",
						    next_feerate_min,
						    last_feerate,
						    *feerate_per_kw);
			*feerate_per_kw = next_feerate_min;
		}
	}

	/* channeld would refuse this too, but only after marking a splice in
	 * progress, which then blocks the next splice_init. */
	if (!*force_feerate
	    && !channel->ignore_fee_limits
	    && !cmd->ld->config.ignore_fee_limits
	    && *feerate_per_kw > our_feerate_max(cmd->ld, NULL))
		return command_fail(cmd, JSONRPC2_INVALID_PARAMS,
				    "Feerate %u is above the most we'll pay"
				    " (%u)",
				    *feerate_per_kw,
				    our_feerate_max(cmd->ld, NULL));

	if (command_check_only(cmd))
		return command_check_done(cmd);

	if (!initialpsbt)
		initialpsbt = create_psbt(cmd, 0, 0, 0);
	if (!validate_psbt(initialpsbt))
		return command_fail(cmd,
				    SPLICE_INPUT_ERROR,
				    "PSBT failed to validate.");

	log_debug(cmd->ld->log, "splice_init input PSBT version %d,"
		  " feerate: %u",
		  initialpsbt->version,
		  *feerate_per_kw);

	cc = tal(cmd, struct splice_command);

	list_add_tail(&cmd->ld->splice_commands, &cc->list);
	tal_add_destructor(cc, destroy_splice_command);

	cc->cmd = cmd;
	cc->channel = channel;
	cc->stfu_req_info = NULL;
	cc->skip_stfu = *skip_stfu;
	cc->signing = false;
	cc->sigs_saved = false;
	cc->sigs_timer = NULL;
	cc->claims_new = false;
	cc->user_psbt_ver = initialpsbt->version;

	if (initialpsbt->version != 2 && !psbt_set_version(initialpsbt, 2))
		return command_fail(cmd,
				    SPLICE_INPUT_ERROR,
				    "Splice failed to convert to v2");
	if (splice_psbt_adds_coinbase(cmd->ld, channel, initialpsbt))
		return command_fail(cmd,
				    SPLICE_INPUT_ERROR,
				    "A splice can't spend a coinbase output.");

	msg = towire_channeld_splice_init(NULL, initialpsbt, *relative_amount,
					  *feerate_per_kw, *force_feerate,
					  *skip_stfu);

	subd_send_msg(channel->owner, take(msg));
	return command_still_pending(cmd);
}

static struct command_result *json_splice_update(struct command *cmd,
						 const char *buffer,
						 const jsmntok_t *obj UNNEEDED,
						 const jsmntok_t *params)
{
	struct channel *channel;
	struct splice_command *cc;
	const struct channel_inflight *prior;
	struct wally_psbt *psbt;

	if (!param(cmd, buffer, params,
		  p_req("channel_id", param_channel_for_splice, &channel),
		  p_req("psbt", param_psbt, &psbt),
		  NULL))
		return command_param_failed();

	if (splice_command_for_chan(cmd->ld, channel))
		return command_fail(cmd,
				    SPLICE_BUSY_ERROR,
				    "Currently waiting on previous splice"
				    " command to finish.");
	if (!validate_psbt(psbt))
		return command_fail(cmd,
				    SPLICE_INPUT_ERROR,
				    "PSBT failed to validate.");

	log_debug(cmd->ld->log, "splice_update input PSBT version %d",
		  psbt->version);

	cc = tal(cmd, struct splice_command);

	list_add_tail(&cmd->ld->splice_commands, &cc->list);
	tal_add_destructor(cc, destroy_splice_command);

	cc->cmd = cmd;
	cc->channel = channel;
	cc->stfu_req_info = NULL;
	cc->skip_stfu = false;
	cc->signing = false;
	cc->sigs_saved = false;
	cc->sigs_timer = NULL;
	cc->claims_new = true;
	prior = channel_current_inflight(channel);
	cc->has_prior = (prior != NULL);
	if (prior)
		cc->prior_txid = prior->funding->outpoint.txid;
	cc->user_psbt_ver = psbt->version;

	if (psbt->version != 2 && !psbt_set_version(psbt, 2))
		return command_fail(cmd,
				    SPLICE_INPUT_ERROR,
				    "Splice failed to convert to v2");
	if (splice_psbt_adds_coinbase(cmd->ld, channel, psbt))
		return command_fail(cmd,
				    SPLICE_INPUT_ERROR,
				    "A splice can't spend a coinbase output.");

	subd_send_msg(channel->owner,
		      take(towire_channeld_splice_update(NULL, psbt)));
	return command_still_pending(cmd);
}

static struct command_result *single_splice_signed(struct command *cmd,
						   struct channel *channel,
						   struct wally_psbt *psbt,
						   bool sign_first,
						   bool *success)
{
	struct splice_command *cc;
	struct channel_inflight *inflight;
	struct bitcoin_txid txid;
	u8 *msg;
	char *err;

	if (splice_command_for_chan(cmd->ld, channel))
		return command_fail(cmd,
				    SPLICE_BUSY_ERROR,
				    "Currently waiting on previous splice"
				    " command to finish.");

	cc = tal(cmd, struct splice_command);

	list_add_tail(&cmd->ld->splice_commands, &cc->list);
	tal_add_destructor(cc, destroy_splice_command);

	cc->cmd = cmd;
	cc->channel = channel;
	cc->stfu_req_info = NULL;
	cc->skip_stfu = false;
	cc->signing = true;
	cc->sigs_saved = false;
	cc->sigs_timer = NULL;
	cc->claims_new = false;
	memset(&cc->signed_txid, 0, sizeof(cc->signed_txid));
	cc->user_psbt_ver = psbt->version;

	if (psbt->version != 2 && !psbt_set_version(psbt, 2))
		return command_fail(cmd,
				    SPLICE_INPUT_ERROR,
				    "Splice failed to convert to v2");

	/* libwally can't extract a tx whose outputs come to more than
	 * max supply, and channeld does. */
	err = interactive_tx_add_output_check_max_money(tmpctx, psbt,
							AMOUNT_SAT(0));
	if (err)
		return command_fail(cmd, SPLICE_INPUT_ERROR, "%s", err);

	/* An earlier splice_signed may have had channeld save our signatures
	 * for this splice, and failed with 364: while the peer's hadn't come,
	 * or as the broadcast failed.  channeld won't take ours again, so this
	 * one would only be refused, or fail as if the splice couldn't
	 * confirm.  Say at once what the earlier one did, with the signed psbt
	 * if the peer's signatures are in too.  (After the check above, since
	 * the txid needs the tx.)  We only wait for the peer's when we sign
	 * first: when they sign first, theirs come before splice_signed. */
	psbt_txid(tmpctx, psbt, &txid, NULL);
	cc->signed_txid = txid;

	/* Once the splice has locked in, its inflight is gone, and channeld
	 * would only say the channel hasn't begun a splice: say it has locked
	 * in, with its txid. */
	if (bitcoin_txid_eq(&txid, &channel->funding.txid)) {
		struct json_stream *js;

		js = json_stream_fail(cmd, SPLICE_MAY_BE_COMMITTED,
				      tal_fmt(tmpctx, "Splice %s has already"
					      " locked in: it is the channel's"
					      " funding",
					      fmt_bitcoin_txid(tmpctx, &txid)));
		json_add_txid(js, "txid", &txid);
		json_object_end(js);
		return command_failed(cmd, js);
	}

	inflight = channel_inflight_find(channel, &txid);
	if (inflight && inflight->i_sent_sigs)
		return splice_signed_saved_failure(cmd, &txid,
						   inflight->remote_tx_sigs
						   ? "both sides' signatures"
						     " for it are already"
						     " saved"
						   : "our signatures for it"
						     " are already saved, and"
						     " the peer's have not"
						     " come",
						   NULL,
						   inflight->remote_tx_sigs
						   ? inflight->funding_psbt
						   : NULL);

	/* Disconnected, a splice which needs no more of our signatures is
	 * still finished by the reconnect: the peer may have dropped just
	 * after its tx_signatures, before we were called. */
	if (!channel->owner || !streq(channel->owner->name, "channeld")) {
		if (inflight && inflight == splice_finishes_alone(channel))
			return splice_may_confirm_failure(cmd, &txid,
							  channel->owner
							  ? "Channel hasn't"
							    " finished connecting"
							  : "Channel is"
							    " disconnected",
							  tal_fmt(tmpctx, "splice"
								  " %s needs no"
								  " more of our"
								  " signatures and"
								  " the next"
								  " reconnect"
								  " finishes it",
								  fmt_bitcoin_txid(tmpctx,
										   &txid)),
							  NULL, NULL);
		return splice_owner_check(cmd, channel);
	}

	/* Update "funding" psbt now */
	tal_free(channel->funding_psbt);
	channel->funding_psbt = clone_psbt(channel, psbt);
	wallet_channel_save(cmd->ld->wallet, channel);

	log_debug(channel->log, "Sending splice_signed for splice %s to channeld",
		  fmt_bitcoin_txid(tmpctx, &txid));
	msg = towire_channeld_splice_signed(tmpctx, psbt, sign_first);
	subd_send_msg(channel->owner, take(msg));
	if (success)
		*success = true;
	return command_still_pending(cmd);
}

static struct command_result *json_splice_signed(struct command *cmd,
						 const char *buffer,
						 const jsmntok_t *obj UNNEEDED,
						 const jsmntok_t *params)
{
	struct channel *channel, **channels;
	struct wally_psbt *psbt;
	struct channel_id *channel_ids;
	struct command_result *result;
	bool *sign_first;
	bool success;

	if (!param_check(cmd, buffer, params,
			 p_req("psbt", param_psbt, &psbt),
			 p_opt("channel_id", param_channel_for_splice_signed,
			       &channel),
			 p_opt_def("sign_first", param_bool, &sign_first, false),
			 NULL))
		return command_param_failed();

	if (!validate_psbt(psbt))
		return command_fail(cmd, SPLICE_INPUT_ERROR,
				    "PSBT failed to validate.");

	log_debug(cmd->ld->log, "splice_signed input PSBT version %d",
		  psbt->version);

	/* If a single channel is specified, we do that and finish. */
	if (channel) {
		if (command_check_only(cmd))
			return command_check_done(cmd);
		return single_splice_signed(cmd, channel, psbt, *sign_first,
					    NULL);
	}

	if (!psbt_get_channel_ids(tmpctx, psbt, &channel_ids))
		return command_fail(cmd, SPLICE_INPUT_ERROR,
				    "Unable to find channel_ids in psbt.");

	/* We load into channels in a seperate pass to do checks before
	 * beginning in earnest. */
	channels = tal_arr(tmpctx, struct channel*, tal_count(channel_ids));
	for (size_t i = 0; i < tal_count(channels); i++) {
		result = channel_for_splice(cmd, &channel_ids[i], &channels[i],
					    true, true);
		if (result)
			return result;
	}

	if (command_check_only(cmd))
		return command_check_done(cmd);

	/* Now execute the splice event for each channel */
	/* TODO: We need to intelligently choose the order of channel to splice,
	 * store the signatures received on each run, and pass them to the next
	 */
	for (size_t i = 0; i < tal_count(channels); i++) {
		success = false;
		result = single_splice_signed(cmd, channels[i], psbt,
					      *sign_first, &success);
		/* If one channel fails, we stop there and return the error */
		if (!success)
			return result;
	}

	/* If we did multiple channels, just return the last one */
	return result;
}

static struct command_result *json_stfu_channels(struct command *cmd,
						 const char *buffer,
						 const jsmntok_t *obj UNNEEDED,
						 const jsmntok_t *params)
{
	struct channel *channel, **channels;
	const jsmntok_t *channel_ids_tok, *channel_id_tok;
	struct command_result *result;
	struct splice_command *cc;
	struct stfu_req_info *req;
	size_t i;

	if (!param_check(cmd, buffer, params,
			 p_opt("channel_ids", param_array, &channel_ids_tok),
			 NULL))
		return command_param_failed();

	channels = tal_arr(cmd, struct channel*, 0);
	json_for_each_arr(i, channel_id_tok, channel_ids_tok) {
		result = param_channel_for_splice(cmd, NULL, buffer, channel_id_tok,
						  &channel);
		if (result)
			return result;
		if (splice_command_for_chan(cmd->ld, channel))
			return command_fail(cmd,
					    SPLICE_BUSY_ERROR,
					    "Currently waiting on previous"
					    " splice command to finish.");

		tal_arr_expand(&channels, channel);
	}

	if (!tal_count(channels))
		return command_fail_badparam(cmd, "channel_ids", buffer,
					     channel_ids_tok,
					     "Must specify a channel");

	if (command_check_only(cmd))
		return command_check_done(cmd);

	req = tal(cmd, struct stfu_req_info);

	/* Next we split into multiple `stfu` commands. The final command to
	 * return finish the cmd response */
	req->results = tal_arr(cmd, struct stfu_result*, 0);
	req->channel_ids = tal_arr(cmd, struct channel_id*,
				   tal_count(channels));

	for (i = 0; i < tal_count(channels); i++) {
		channel = channels[i];

		req->channel_ids[i] = tal(req->channel_ids, struct channel_id);
		*req->channel_ids[i] = channel->cid;

		cc = tal(cmd, struct splice_command);

		list_add_tail(&cmd->ld->splice_commands, &cc->list);
		tal_add_destructor(cc, destroy_splice_command);

		cc->cmd = cmd;
		cc->channel = channel;
		cc->stfu_req_info = req;
		cc->skip_stfu = false;
		cc->signing = false;
		cc->sigs_saved = false;
		cc->sigs_timer = NULL;
		cc->claims_new = false;

		log_debug(channel->log, "Asking channeld for quiescence");
		subd_send_msg(channel->owner, take(towire_channeld_stfu(NULL)));
	}

	return command_still_pending(cmd);
}

static struct command_result *json_abort_channels(struct command *cmd,
						  const char *buffer,
						  const jsmntok_t *obj UNNEEDED,
						  const jsmntok_t *params)
{
	struct channel **channels;
	struct channel *channel;
	const jsmntok_t *channel_ids_tok, *channel_id_tok;
	struct command_result *result;
	struct json_stream *response;
	char **refused;
	size_t i;

	if (!param_check(cmd, buffer, params,
			 p_opt("channel_ids", param_array, &channel_ids_tok),
			 NULL))
		return command_param_failed();

	channels = tal_arr(cmd, struct channel*, 0);
	refused = tal_arr(cmd, char *, 0);
	json_for_each_arr(i, channel_id_tok, channel_ids_tok) {
		struct channel_inflight *inflight;

		result = param_channel_for_splice(cmd, NULL, buffer, channel_id_tok,
						  &channel);
		if (result)
			return result;

		/* BOLT #2:
		 * A sending node:
		 *   - MUST NOT have already transmitted `tx_signatures`
		 */
		inflight = channel_current_inflight(channel);
		if (inflight && inflight->i_sent_sigs
		    && !inflight->remote_tx_sigs
		    && !cmd->ld->dev_splice_abort_after_sigs) {
			tal_arr_expand(&refused,
				       tal_fmt(refused,
					       "Can't abort channel %s: we"
					       " already sent tx_signatures for"
					       " splice %s.  It completes when"
					       " the peer sends theirs, which a"
					       " reconnect asks for; if the peer"
					       " never does, `close` the"
					       " channel",
					       fmt_channel_id(tmpctx,
							      &channel->cid),
					       fmt_bitcoin_txid(tmpctx,
								&inflight->funding->outpoint.txid)));
			continue;
		}
		tal_arr_expand(&channels, channel);
	}

	if (!tal_count(channels) && !tal_count(refused))
		return command_fail_badparam(cmd, "channel_ids", buffer,
					     channel_ids_tok,
					     "Must specify a channel");

	/* Nothing we can abort: say why */
	if (!tal_count(channels)) {
		/* tal_strjoin wants it NULL-terminated */
		tal_arr_expand(&refused, NULL);
		return command_fail(cmd, SPLICE_INVALID_CHANNEL_STATE, "%s",
				    tal_strjoin(tmpctx, refused, "; ",
						STR_NO_TRAIL));
	}

	if (command_check_only(cmd))
		return command_check_done(cmd);

	for (i = 0; i < tal_count(channels); i++)
		subd_send_msg(channels[i]->owner,
			      take(towire_channeld_abort(NULL)));

	response = json_stream_success(cmd);
	if (tal_count(refused)) {
		json_array_start(response, "refused");
		for (i = 0; i < tal_count(refused); i++)
			json_add_string(response, NULL, refused[i]);
		json_array_end(response);
	}
	return command_success(cmd, response);
}

static const struct json_command splice_init_command = {
	"splice_init",
	json_splice_init,
};
AUTODATA(json_command, &splice_init_command);

static const struct json_command splice_update_command = {
	"splice_update",
	json_splice_update,
};
AUTODATA(json_command, &splice_update_command);

static const struct json_command splice_signed_command = {
	"splice_signed",
	json_splice_signed,
};
AUTODATA(json_command, &splice_signed_command);

static const struct json_command stfu_channels_command = {
	"stfu_channels",
	json_stfu_channels,
};
AUTODATA(json_command, &stfu_channels_command);

static const struct json_command abort_channels_command = {
	"abort_channels",
	json_abort_channels,
};
AUTODATA(json_command, &abort_channels_command);

static struct command_result *json_dev_feerate(struct command *cmd,
					       const char *buffer,
					       const jsmntok_t *obj UNNEEDED,
					       const jsmntok_t *params)
{
	u32 *feerate;
	struct node_id *id;
	struct peer *peer;
	struct json_stream *response;
	struct channel *channel;
	const u8 *msg;
	bool more_than_one;

	if (!param_check(cmd, buffer, params,
			 p_req("id", param_node_id, &id),
			 p_req("feerate", param_number, &feerate),
			 NULL))
		return command_param_failed();

	peer = peer_by_id(cmd->ld, id);
	if (!peer)
		return command_fail(cmd, LIGHTNINGD, "Peer not connected");

	channel = peer_any_channel_bystate(peer, channel_state_can_add_htlc,
					   &more_than_one);
	if (!channel || !channel->owner)
		return command_fail(cmd, LIGHTNINGD, "Peer bad state");
	/* This is a dev command: fix the api if you need this! */
	if (more_than_one)
		return command_fail(cmd, LIGHTNINGD, "More than one channel");

	if (command_check_only(cmd))
		return command_check_done(cmd);

	msg = towire_channeld_feerates(NULL, *feerate,
				       feerate_min(cmd->ld, NULL),
				       feerate_max(cmd->ld, NULL),
				       our_feerate_max(cmd->ld, NULL),
				       channel->ignore_fee_limits
				       || cmd->ld->config.ignore_fee_limits,
				       penalty_feerate(cmd->ld->topology),
				       opening_feerate(cmd->ld->topology),
				       splice_feerate(cmd->ld->topology, cmd->ld));
	subd_send_msg(channel->owner, take(msg));

	response = json_stream_success(cmd);
	json_add_node_id(response, "id", id);
	json_add_u32(response, "feerate", *feerate);

	return command_success(cmd, response);
}

static const struct json_command dev_feerate_command = {
	"dev-feerate",
	json_dev_feerate,
	.dev_only = true,
};
AUTODATA(json_command, &dev_feerate_command);

static struct command_result *json_dev_peer_shachain(struct command *cmd,
						     const char *buffer,
						     const jsmntok_t *obj UNNEEDED,
						     const jsmntok_t *params)
{
	struct sha256 *shachain_seed;
	struct node_id *id;
	struct peer *peer;
	struct channel *channel;
	const u8 *msg;
	bool more_than_one;

	if (!param_check(cmd, buffer, params,
			 p_req("id", param_node_id, &id),
			 p_req("seed", param_sha256, &shachain_seed),
			 NULL))
		return command_param_failed();

	peer = peer_by_id(cmd->ld, id);
	if (!peer)
		return command_fail(cmd, LIGHTNINGD, "Peer not connected");

	channel = peer_any_channel_bystate(peer, channel_state_can_add_htlc, &more_than_one);
	if (!channel || !channel->owner)
		return command_fail(cmd, LIGHTNINGD, "Peer bad state");
	/* This is a dev command: fix the api if you need this! */
	if (more_than_one)
		return command_fail(cmd, LIGHTNINGD, "More than one channel");

	if (command_check_only(cmd))
		return command_check_done(cmd);

	msg = towire_channeld_dev_peer_shachain(NULL, shachain_seed);
	subd_send_msg(channel->owner, take(msg));

	return command_success(cmd, json_stream_success(cmd));
}

static const struct json_command dev_peer_shachain_command = {
	"dev-peer-shachain",
	json_dev_peer_shachain,
	.dev_only = true,
};
AUTODATA(json_command, &dev_peer_shachain_command);

static void quiesce_reply(struct subd *channeld UNUSED,
			  const u8 *reply,
			  const int *fds UNUSED,
			  struct command *cmd)
{
	struct json_stream *response;

	response = json_stream_success(cmd);
	was_pending(command_success(cmd, response));
}

static struct command_result *json_dev_quiesce(struct command *cmd,
					       const char *buffer,
					       const jsmntok_t *obj UNNEEDED,
					       const jsmntok_t *params)
{
	struct node_id *id;
	struct peer *peer;
	struct channel *channel;
	const u8 *msg;
	bool more_than_one;

	if (!param_check(cmd, buffer, params,
			 p_req("id", param_node_id, &id),
			 NULL))
		return command_param_failed();

	peer = peer_by_id(cmd->ld, id);
	if (!peer)
		return command_fail(cmd, LIGHTNINGD, "Peer not connected");

	/* FIXME: If this becomes a real API, check for OPT_QUIESCE! */
	channel = peer_any_channel_bystate(peer, channel_state_wants_peercomms,
					   &more_than_one);
	if (!channel || !channel->owner)
		return command_fail(cmd, LIGHTNINGD, "Peer bad state");
	/* This is a dev command: fix the api if you need this! */
	if (more_than_one)
		return command_fail(cmd, LIGHTNINGD, "More than one channel");

	if (command_check_only(cmd))
		return command_check_done(cmd);

	msg = towire_channeld_dev_quiesce(NULL);
	subd_req(channel->owner, channel->owner, take(msg), -1, 0,
		 quiesce_reply, cmd);
	return command_still_pending(cmd);
}

static const struct json_command dev_quiesce_command = {
	"dev-quiesce",
	json_dev_quiesce,
	.dev_only = true,
};
AUTODATA(json_command, &dev_quiesce_command);
