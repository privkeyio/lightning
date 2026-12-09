"""The max_htlc_value_in_flight a peer sets in a splice (lightning-blake2b/bolts#20).

l2 plays a peer like Lightning Fork: it requires 99% of the capacity, at
opening (--dev-max-htlc-value-in-flight) and in each splice_init and
splice_ack (--dev-splice-inflight-cap-pct), but in no tx_init_rbf or
tx_ack_rbf.  l1 is the node under test: its sending cap, the total its
offered HTLCs are kept within, rises one channel_reestablish exchange after
the cap it uses for l2, and only while l2 sets option_splice_inflight_cap.
"""
from fixtures import *  # noqa: F401,F403
from pyln.client import RpcError
from utils import wait_for, only_one, first_scid, TEST_NETWORK, TIMEOUT
import pytest


pytestmark = [
    pytest.mark.skipif(TEST_NETWORK != 'regtest',
                       reason='elementsd doesnt yet support PSBT features we need'),
    pytest.mark.openchannel('v1'),
]

OPENING = 990000000   # msat: 99% of the 1,000,000 sat opening
RAISED = 1980000000   # msat: 99% of 2,000,000 sat
RAISED2 = 2970000000  # msat: 99% of 3,000,000 sat
REQUIRES_CAP = {'dev-max-htlc-value-in-flight': OPENING,
                'dev-splice-inflight-cap-pct': 99}
CAP_ERRORS = ['Bad peer_add_htlc', 'Peer permanent failure']


def _nodes(node_factory, l2_opts={}):
    opts = {'may_reconnect': True, 'dev-no-reconnect': None}
    l2o = dict(opts, **REQUIRES_CAP)
    l2o.update(l2_opts)
    l1, l2 = node_factory.line_graph(2, fundamount=1000000, wait_for_announce=True,
                                     opts=[dict(opts), l2o])
    # For the splices in
    l1.fundwallet(5000000)
    return l1, l2


def _chan(node):
    return only_one(node.rpc.listpeerchannels()['channels'])


def _caps(node):
    """(cap used for the peer, sending cap, htlc_maximum_msat)"""
    c = _chan(node)
    return (int(c['their_max_htlc_value_in_flight_msat']),
            int(c['our_send_max_htlc_value_in_flight_msat']),
            int(c['updates']['local']['htlc_maximum_msat']))


def _possible(node):
    """htlc_max_possible_send(): capacity minus reserve, within the sending cap"""
    c = _chan(node)
    return min(int(c['our_send_max_htlc_value_in_flight_msat']),
               int(c['total_msat']) - int(c['their_reserve_msat']))


def _pay(payer, payee, amount_msat):
    label = 'cap-{}'.format(len(payee.rpc.listinvoices()['invoices']))
    inv = payee.dev_invoice(amount_msat=amount_msat, label=label,
                            description=label, dev_routes=[])
    route = [{'id': payee.info['id'], 'channel': first_scid(payer, payee),
              'amount_msat': amount_msat, 'delay': 18, 'style': 'tlv'}]
    payer.rpc.sendpay(route, inv['payment_hash'],
                      payment_secret=inv['payment_secret'],
                      amount_msat=amount_msat)
    return payer.rpc.waitsendpay(inv['payment_hash'], timeout=TIMEOUT)


def _pay_fails(payer, payee, amount_msat):
    """Refused by payer's own channeld for the sending cap."""
    with pytest.raises(RpcError, match=r'maximum value exceeded'):
        _pay(payer, payee, amount_msat)


def _lock(l1, l2, bitcoind):
    l1.daemon.wait_for_log(r'CHANNELD_NORMAL to CHANNELD_AWAITING_SPLICE')
    l2.daemon.wait_for_log(r'CHANNELD_NORMAL to CHANNELD_AWAITING_SPLICE')
    bitcoind.generate_block(6, wait_for_mempool=1)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


def _splice_in(l1, l2, bitcoind, amount):
    l1.rpc.splicein(l1.get_channel_id(l2), str(amount))
    _lock(l1, l2, bitcoind)


def _splice_out(l1, l2, bitcoind, amount):
    l1.rpc.spliceout(l1.get_channel_id(l2), str(amount))
    _lock(l1, l2, bitcoind)


def _rbf_feerates(node, step):
    """Raise node's feerates before an RBF attempt, so the replacement pays
    more in total than the attempt it replaces whichever wallet coins each
    spends (bitcoind refuses one that pays less)."""
    node.set_feerates([f * (step + 1) for f in (15000, 11000, 7500, 3750)])


def _connected(l1, l2):
    wait_for(lambda: _chan(l1)['peer_connected'] and _chan(l2)['peer_connected'])
    for n in (l1, l2):
        n.daemon.wait_for_log(r'peer_in WIRE_CHANNEL_REESTABLISH')


def _reconnect(l1, l2):
    l1.rpc.disconnect(l2.info['id'], force=True)
    wait_for(lambda: not _chan(l1)['peer_connected'] and not _chan(l2)['peer_connected'])
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    _connected(l1, l2)


def _restart(node, l1, l2, opts_change=None):
    node.stop()
    if opts_change:
        opts_change(node.daemon.opts)
    node.start()
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    _connected(l1, l2)


def _check_clean(*nodes):
    for n in nodes:
        for err in CAP_ERRORS:
            assert not n.daemon.is_in_log(err), err
        assert _chan(n)['state'] == 'CHANNELD_NORMAL'


@pytest.mark.parametrize('restart', [False, True])
def test_splice_inflight_cap_rises(node_factory, bitcoind, restart):
    """The sending cap rises at the second exchange after the lock, also
    when l1 restarts in between."""
    l1, l2 = _nodes(node_factory)
    assert _caps(l1) == (OPENING, OPENING, OPENING)

    _splice_in(l1, l2, bitcoind, 1000000)
    assert l1.daemon.is_in_log(r'the peer set {}msat for the splice that locked'.format(RAISED))
    # The splice locked on this connection: nothing changes yet.
    assert _caps(l1) == (OPENING, OPENING, OPENING)
    _pay_fails(l1, l2, 1200000000)

    # First exchange: the cap used for l2 rises, the sending cap keeps the
    # cap used at the previous exchange, and so does htlc_maximum_msat.
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, OPENING, OPENING))
    _pay_fails(l1, l2, 1200000000)
    _pay(l1, l2, 500000000)

    # Second exchange: now l1 sends up to it, and advertises it.
    if restart:
        _restart(l1, l1, l2)
    else:
        _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))
    _pay(l1, l2, 1200000000)
    assert l1.daemon.is_in_log(r'htlc_maximum_msat {}msat -> {}msat'.format(OPENING, RAISED))
    # l2's graph gets the new channel_update.
    wait_for(lambda: [c['htlc_maximum_msat'] for c in l2.rpc.listchannels(first_scid(l1, l2))['channels']
                      if c['source'] == l1.info['id']] == [RAISED])

    # And it survives a restart of either side.
    _restart(l2, l1, l2)
    _restart(l1, l1, l2)
    assert _caps(l1) == (RAISED, RAISED, RAISED)
    _check_clean(l1, l2)


def test_splice_inflight_cap_peer_without_bit(node_factory, bitcoind):
    """A peer that doesn't set option_splice_inflight_cap (it may record the
    values without applying them) keeps the opening cap for our HTLCs; once
    it sets it, the recorded value counts without a new splice, one exchange
    later; if it stops, the sending cap falls back at once."""
    no_bit = {'dev-force-features': '-517', 'allow_warning': True}
    l1, l2 = _nodes(node_factory, no_bit)

    _splice_in(l1, l2, bitcoind, 1000000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    # We raise the cap we use for l2 on our records, but never send above
    # the opening one.
    assert _caps(l1) == (RAISED, OPENING, OPENING)
    _pay_fails(l1, l2, 1000000000)
    _pay(l1, l2, 980000000)
    _restart(l1, l1, l2)
    assert _caps(l1) == (RAISED, OPENING, OPENING)
    _pay(l2, l1, 900000000)
    _pay_fails(l1, l2, 1000000000)

    # l2 upgrades: the first exchange it sets the bit at still keeps the
    # opening cap, the next one uses the value recorded from the splice.
    def drop_force(opts):
        del opts['dev-force-features']
    _restart(l2, l1, l2, drop_force)
    assert _caps(l1) == (RAISED, OPENING, OPENING)
    _pay_fails(l1, l2, 1000000000)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))
    _pay(l1, l2, 1200000000)
    _pay(l2, l1, 1200000000)

    # l2 goes back: the sending cap and htlc_maximum_msat fall at once,
    # while the cap used for l2 never does.
    def add_force(opts):
        opts['dev-force-features'] = '-517'
    _restart(l2, l1, l2, add_force)
    wait_for(lambda: _caps(l1) == (RAISED, OPENING, OPENING))
    _pay_fails(l1, l2, 1000000000)
    _check_clean(l1, l2)


def test_splice_inflight_cap_rbf_without_tlv(node_factory, bitcoind):
    """An RBF attempt without the TLV keeps the value from the attempt
    before it: l2 sets none in tx_ack_rbf."""
    l1, l2 = _nodes(node_factory)
    # The RBF attempt can't spend the first one's change.
    l1.fundwallet(2000000)
    chan_id = l1.get_channel_id(l2)

    l1.rpc.splicein(chan_id, "1000000")
    l1.daemon.wait_for_log(r'CHANNELD_NORMAL to CHANNELD_AWAITING_SPLICE')
    _rbf_feerates(l1, 1)
    rbf_txid = l1.rpc.splicein(chan_id, "1000000")['txid']
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_AWAITING_SPLICE')
    assert l2.daemon.is_in_log(r'peer_out WIRE_TX_ACK_RBF')
    wait_for(lambda: bitcoind.rpc.getrawmempool() == [rbf_txid])
    rows = l1.db_query("SELECT remote_max_htlc_inflight AS cap"
                       " FROM channel_funding_inflights ORDER BY funding_feerate;")
    assert [r['cap'] for r in rows] == [RAISED, RAISED]

    bitcoind.generate_block(6, wait_for_mempool=rbf_txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    assert _chan(l1)['funding_txid'] == rbf_txid
    assert l1.daemon.is_in_log(r'the peer set {}msat for the splice that locked'.format(RAISED))

    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))
    _pay(l1, l2, 1200000000)
    _check_clean(l1, l2)


def test_splice_inflight_cap_two_splices(node_factory, bitcoind):
    """Two splices lock before any reconnection: the higher value applies."""
    l1, l2 = _nodes(node_factory)

    _splice_in(l1, l2, bitcoind, 1000000)
    _splice_in(l1, l2, bitcoind, 1000000)
    assert l1.daemon.is_in_log(r'the peer set {}msat for the splice that locked'.format(RAISED2))
    assert _caps(l1) == (OPENING, OPENING, OPENING)

    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED2, OPENING, OPENING))
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED2, RAISED2, RAISED2))
    _pay(l1, l2, 2500000000)

    # A third splice after those reconnections raises it again.
    _splice_in(l1, l2, bitcoind, 1000000)
    _reconnect(l1, l2)
    assert _caps(l1)[1] == RAISED2
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (3960000000, 3960000000, 3960000000))
    _check_clean(l1, l2)


def test_splice_inflight_cap_splice_out(node_factory, bitcoind):
    """A splice-out lowers htlc_maximum_msat to capacity minus reserve; the
    caps never fall; a splice-in brings htlc_maximum_msat back up."""
    l1, l2 = _nodes(node_factory)
    _splice_in(l1, l2, bitcoind, 1000000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))

    _splice_out(l1, l2, bitcoind, 500000)
    # Lowered as the splice locks, before any reconnection.
    wait_for(lambda: _caps(l1)[2] == _possible(l1))
    _reconnect(l1, l2)
    assert _caps(l1)[2] == _possible(l1)
    their, send, htlcmax = _caps(l1)
    assert (their, send) == (RAISED, RAISED)
    assert htlcmax < 1500000000

    _splice_in(l1, l2, bitcoind, 500000)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1)[2] == _possible(l1))
    assert _caps(l1)[2] > htlcmax
    _check_clean(l1, l2)


def _graph_htlcmax(l1, l2):
    """htlc_maximum_msat of l1's channel_update in l2's graph"""
    return [c['htlc_maximum_msat'] for c in l2.rpc.listchannels(first_scid(l1, l2))['channels']
            if c['source'] == l1.info['id']]


def test_splice_inflight_cap_raise_then_splice_out(node_factory, bitcoind):
    """After the cap rises, a splice-out lowers htlc_maximum_msat to what the
    channel can send as it locks, before any reconnection, and the peer's
    graph gets that value, never one above the capacity; a later splice-in
    brings it back up to the sending cap."""
    l1, l2 = _nodes(node_factory)
    _splice_in(l1, l2, bitcoind, 1000000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))
    wait_for(lambda: _graph_htlcmax(l1, l2) == [RAISED])

    # Down to about 500,000 sat: below the raised cap, and below the opening.
    _splice_out(l1, l2, bitcoind, 1500000)
    c = _chan(l1)
    assert int(c['total_msat']) < OPENING
    their, send, htlcmax = _caps(l1)
    assert (their, send) == (RAISED, RAISED)
    assert htlcmax == _possible(l1)
    assert htlcmax <= int(c['total_msat'])
    wait_for(lambda: _graph_htlcmax(l1, l2) == [htlcmax])
    _pay(l1, l2, htlcmax // 2)

    # A reconnection keeps it there.
    _reconnect(l1, l2)
    assert _caps(l1) == (RAISED, RAISED, htlcmax)

    # A splice-in brings it back up to the sending cap.
    _splice_in(l1, l2, bitcoind, 2000000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1)[2] == _possible(l1))
    assert _caps(l1)[2] > OPENING
    wait_for(lambda: _graph_htlcmax(l1, l2) == [_caps(l1)[2]])
    _check_clean(l1, l2)


def test_splice_inflight_cap_setchannel(node_factory, bitcoind):
    """setchannel's htlcmax isn't undone at the next reconnection: the
    sending cap bounds it, and it comes back to it afterwards."""
    l1, l2 = _nodes(node_factory)
    _splice_in(l1, l2, bitcoind, 1000000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))

    l1.rpc.setchannel(l2.info['id'], htlcmax=1500000000)
    assert _caps(l1)[2] == 1500000000
    _reconnect(l1, l2)
    _restart(l1, l1, l2)
    assert _caps(l1)[2] == 1500000000

    # A splice-out to below it lowers it; the splice-in back restores
    # the operator's value, not the cap.
    _splice_out(l1, l2, bitcoind, 700000)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1)[2] == _possible(l1))
    assert _caps(l1)[2] < 1500000000
    _splice_in(l1, l2, bitcoind, 700000)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1)[2] == 1500000000)
    _reconnect(l1, l2)
    assert _caps(l1) == (RAISED, RAISED, 1500000000)
    _check_clean(l1, l2)

    # A value far above what the channel can send is kept as the
    # operator's: htlcmax follows the capacity up to it, so the next
    # splice-in raises it with the channel.
    l1.rpc.setchannel(l2.info['id'], htlcmax=10**15)
    assert _caps(l1)[2] == _possible(l1)
    followed = _caps(l1)[2]
    _splice_in(l1, l2, bitcoind, 1000000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1)[1] > RAISED)
    wait_for(lambda: _caps(l1)[2] == _possible(l1))
    assert _caps(l1)[2] > followed
    _check_clean(l1, l2)


def test_splice_inflight_cap_setchannel_before_upgrade(node_factory, bitcoind):
    """An htlcmax setchannel set before we stored it is lowered when the
    channel can't send it, but doesn't then follow the cap back up past it."""
    l1, l2 = _nodes(node_factory)
    _splice_in(l1, l2, bitcoind, 1000000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))

    l1.rpc.setchannel(l2.info['id'], htlcmax=1500000000)
    l1.stop()
    l1.db_manip("UPDATE channels SET htlcmax_user = NULL, inflight_cap_htlcmax = NULL")
    l1.start()
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    _connected(l1, l2)
    assert _caps(l1)[2] == 1500000000

    _splice_out(l1, l2, bitcoind, 700000)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1)[2] == _possible(l1))
    lowered = _caps(l1)[2]
    assert lowered < 1500000000
    _splice_in(l1, l2, bitcoind, 1700000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    assert _caps(l1)[2] == lowered
    _check_clean(l1, l2)


def test_splice_inflight_cap_restart_before_reconnect(node_factory, bitcoind):
    """l1 restarts between the lock and the first reconnection: only the
    stored pending value carries the raise."""
    l1, l2 = _nodes(node_factory)
    _splice_in(l1, l2, bitcoind, 1000000)
    assert _caps(l1) == (OPENING, OPENING, OPENING)

    l1.stop()
    row = only_one(l1.db_query("SELECT inflight_cap_pending AS p,"
                               " inflight_cap_opening AS o FROM channels;"))
    assert row == {'p': RAISED, 'o': None}
    assert l1.db_query("SELECT count(*) AS c FROM channel_funding_inflights;")[0]['c'] == 0
    l1.start()
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    _connected(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, OPENING, OPENING))
    _pay_fails(l1, l2, 1200000000)

    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))
    _pay(l1, l2, 1200000000)
    _check_clean(l1, l2)


def test_splice_inflight_cap_rbf_values(node_factory, bitcoind):
    """Each RBF attempt records the value the peer set for it, and one
    without the TLV keeps the one of the last earlier attempt both sides
    signed, not the first's."""
    l1, l2 = _nodes(node_factory, {'dev-splice-rbf-inflight-cap-pct': 95})
    # Each attempt needs inputs the earlier ones don't spend.
    l1.fundwallet(2000000)
    l1.fundwallet(2000000)
    chan_id = l1.get_channel_id(l2)
    second = 1900000000  # 95% of 2,000,000 sat

    l1.rpc.splicein(chan_id, "1000000")
    l1.daemon.wait_for_log(r'CHANNELD_NORMAL to CHANNELD_AWAITING_SPLICE')
    _rbf_feerates(l1, 1)
    l1.rpc.splicein(chan_id, "1000000")
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_AWAITING_SPLICE')

    # l2 sets none from now on: the third attempt keeps the second's value.
    def no_rbf_cap(opts):
        del opts['dev-splice-rbf-inflight-cap-pct']
    _restart(l2, l1, l2, no_rbf_cap)
    _rbf_feerates(l1, 2)
    rbf_txid = l1.rpc.splicein(chan_id, "1000000")['txid']
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_AWAITING_SPLICE')
    wait_for(lambda: bitcoind.rpc.getrawmempool() == [rbf_txid])
    rows = l1.db_query("SELECT remote_max_htlc_inflight AS cap"
                       " FROM channel_funding_inflights ORDER BY funding_feerate;")
    assert [r['cap'] for r in rows] == [RAISED, second, second]

    bitcoind.generate_block(6, wait_for_mempool=rbf_txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    assert _chan(l1)['funding_txid'] == rbf_txid
    assert l1.daemon.is_in_log(r'the peer set {}msat for the splice that locked'.format(second))

    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (second, second, second))
    _pay_fails(l1, l2, 1950000000)
    _pay(l1, l2, 1200000000)
    _check_clean(l1, l2)


def test_splice_inflight_cap_peer_rbf(node_factory, bitcoind):
    """The peer splices and RBFs: its splice_init and tx_init_rbf carry the
    values, and the one of the attempt that confirms applies."""
    l1, l2 = _nodes(node_factory, {'dev-splice-rbf-inflight-cap-pct': 95})
    l2.fundwallet(2000000)
    l2.fundwallet(2000000)
    chan_id = l1.get_channel_id(l2)
    second = 1900000000

    l2.rpc.splicein(chan_id, "1000000")
    l1.daemon.wait_for_log(r'CHANNELD_NORMAL to CHANNELD_AWAITING_SPLICE')
    _rbf_feerates(l2, 1)
    rbf_txid = l2.rpc.splicein(chan_id, "1000000")['txid']
    l1.daemon.wait_for_log(r'peer_in WIRE_TX_INIT_RBF')
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_AWAITING_SPLICE')
    wait_for(lambda: bitcoind.rpc.getrawmempool() == [rbf_txid])
    rows = l1.db_query("SELECT remote_max_htlc_inflight AS cap"
                       " FROM channel_funding_inflights ORDER BY funding_feerate;")
    assert [r['cap'] for r in rows] == [RAISED, second]

    bitcoind.generate_block(6, wait_for_mempool=rbf_txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    assert l1.daemon.is_in_log(r'the peer set {}msat for the splice that locked'.format(second))

    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (second, second, second))
    _check_clean(l1, l2)


def test_splice_inflight_cap_substitution(node_factory, bitcoind):
    """A peer whose my_current_funding_locked names a transaction we don't
    know lost its record of the lock: until the next reconnection our HTLCs
    keep to the opening cap, without the earlier exchanges' floor."""
    l1, l2 = _nodes(node_factory)
    _splice_in(l1, l2, bitcoind, 1000000)
    _reconnect(l1, l2)
    _reconnect(l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))

    l2.daemon.env['CLN_DEV_UNKNOWN_FUNDING_LOCKED'] = '1'
    _restart(l2, l1, l2)
    l1.daemon.wait_for_log(r"my_current_funding_locked doesn't name our last"
                           r" splice_locked: our HTLCs keep to {}msat".format(OPENING))
    wait_for(lambda: _caps(l1) == (RAISED, OPENING, OPENING))
    _pay_fails(l1, l2, 1200000000)
    _pay(l1, l2, 500000000)

    # A restart doesn't lift it before the next reconnection.
    _restart(l1, l1, l2)
    l1.daemon.wait_for_log(r"doesn't name our last splice_locked")
    assert _caps(l1) == (RAISED, OPENING, OPENING)

    del l2.daemon.env['CLN_DEV_UNKNOWN_FUNDING_LOCKED']
    _restart(l2, l1, l2)
    wait_for(lambda: _caps(l1) == (RAISED, RAISED, RAISED))
    _pay(l1, l2, 1200000000)
    _check_clean(l1, l2)
