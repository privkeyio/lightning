from fixtures import *  # noqa: F401,F403
import os
import pytest
import signal
import unittest
import time
from pyln.testing.utils import EXPERIMENTAL_DUAL_FUND
from pyln.client import RpcError
from utils import (
    TEST_NETWORK, TIMEOUT, only_one, wait_for
)


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_disconnect_sig(node_factory, bitcoind):
    # Dual open and splicing both use tx_sig messages. If we have dual enabled, ignore the first one.
    disconnect = ['-WIRE_TX_SIGNATURES']
    if EXPERIMENTAL_DUAL_FUND:
        disconnect = ['=WIRE_TX_SIGNATURES'] + disconnect

    l1 = node_factory.get_node(disconnect=disconnect,
                               options={'dev-no-reconnect': None},
                               may_reconnect=True)
    l2 = node_factory.get_node(may_reconnect=True)
    l1.openchannel(l2, 1000000)

    chan_id = l1.get_channel_id(l2)

    # add extra sats to pay fee
    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)

    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert(result['commitments_secured'] is False)
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert(result['commitments_secured'] is True)
    result = l1.rpc.signpsbt(result['psbt'])
    result = l1.rpc.splice_signed(chan_id, result['signed_psbt'])

    l1.daemon.wait_for_log(r'dev_disconnect: \-WIRE_TX_SIGNATURES')
    time.sleep(.2)

    print("Killing l1 without sending WIRE_TX_SIGNATURES")
    l1.daemon.kill()

    psbt_query = "SELECT funding_psbt FROM channel_funding_inflights;"
    psbt = l2.db_query(psbt_query)[0]['funding_psbt']

    # Restart l1, without disconnect stuff.
    del l1.daemon.opts['dev-no-reconnect']
    del l1.daemon.opts['dev-disconnect']

    # Should reconnect, and reestablish the splice.
    l1.start()

    # Wait until nodes are reconnected
    l1.daemon.wait_for_log(r'peer_in WIRE_CHANNEL_REESTABLISH')
    l2.daemon.wait_for_log(r'peer_in WIRE_CHANNEL_REESTABLISH')

    # l2 only receives l1's signatures now, but it still sent its own.
    wait_for(lambda: l2.db_query(psbt_query)[0]['funding_psbt'] != psbt)
    assert l2.db_query("SELECT i_sent_sigs FROM channel_funding_inflights;")[0]['i_sent_sigs'] == 1

    bitcoind.generate_block(6, wait_for_mempool=1)

    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')

    inv = l2.rpc.invoice(10**2, '3', 'no_3')
    l1.rpc.xpay(inv['bolt11'])

    # Check that the splice doesn't generate a unilateral close transaction
    time.sleep(5)
    assert l1.db_query("SELECT count(*) as c FROM channeltxs;")[0]['c'] == 0


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_bad_shared_input_signature_reconnect(node_factory, bitcoind):
    """A bad shared_input_signature retransmitted on reconnect is caught too."""
    disconnect = ['-WIRE_TX_SIGNATURES']
    if EXPERIMENTAL_DUAL_FUND:
        disconnect = ['=WIRE_TX_SIGNATURES'] + disconnect

    l1 = node_factory.get_node(disconnect=disconnect,
                               options={'dev-no-reconnect': None,
                                        'dev-splice-corrupt-shared-sig': None},
                               may_reconnect=True)
    l2 = node_factory.get_node(may_reconnect=True, allow_warning=True)
    l1.openchannel(l2, 1000000)

    chan_id = l1.get_channel_id(l2)

    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)

    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert(result['commitments_secured'] is True)
    result = l1.rpc.signpsbt(result['psbt'])
    result = l1.rpc.splice_signed(chan_id, result['signed_psbt'])

    l1.daemon.wait_for_log(r'dev_disconnect: \-WIRE_TX_SIGNATURES')
    time.sleep(.2)
    l1.daemon.kill()

    del l1.daemon.opts['dev-no-reconnect']
    del l1.daemon.opts['dev-disconnect']
    l1.start()

    l2.daemon.wait_for_log(r'peer_in WIRE_CHANNEL_REESTABLISH')
    l2.daemon.wait_for_log(r'Bad shared_input_signature')
    l2.daemon.wait_for_log(r'Peer permanent failure in CHANNELD_')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_disconnect_commit(node_factory, bitcoind, executor):
    l1 = node_factory.get_node(options={'dev-no-reconnect': None},
                               may_reconnect=True)
    # Note: for dual-fund, there's a COMMITMENT_SIGNED for the initial tx, before splicing!
    if EXPERIMENTAL_DUAL_FUND:
        disconnects = ['+WIRE_COMMITMENT_SIGNED*2']
    else:
        disconnects = ['+WIRE_COMMITMENT_SIGNED']
    l2 = node_factory.get_node(disconnect=disconnects,
                               options={'dev-no-reconnect': None},
                               may_reconnect=True)
    l1.openchannel(l2, 1000000)

    chan_id = l1.get_channel_id(l2)

    # add extra sats to pay fee
    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)

    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert(result['commitments_secured'] is False)

    executor.submit(l1.rpc.splice_update, chan_id, result['psbt'])

    print("l2 waiting for dev_disconnect msg")

    l2.daemon.wait_for_log(r'dev_disconnect: \+WIRE_COMMITMENT_SIGNED')

    l1.daemon.kill()

    # Restart l1, should reconnect
    del l1.daemon.opts['dev-no-reconnect']

    # Should reconnect, and reestablish the splice.
    l1.start()

    # Splice should be abandoned via tx_abort

    # Wait until nodes are reconnected
    l1.daemon.wait_for_log(r'billboard: Channel ready for use.')
    l2.daemon.wait_for_log(r'billboard: Channel ready for use.')

    # Check that the splice doesn't generate a unilateral close transaction
    time.sleep(5)
    assert l1.db_query("SELECT count(*) as c FROM channeltxs;")[0]['c'] == 0


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_init_fails_on_disconnect(node_factory, bitcoind, executor):
    """splice_init returns an error, rather than waiting for ever, if the
    peer drops the connection instead of answering."""
    l1 = node_factory.get_node(options={'dev-no-reconnect': None},
                               may_reconnect=True)
    l2 = node_factory.get_node(disconnect=['-WIRE_SPLICE_ACK'],
                               options={'dev-no-reconnect': None},
                               may_reconnect=True)
    l1.openchannel(l2, 1000000)
    chan_id = l1.get_channel_id(l2)

    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    fut = executor.submit(l1.rpc.splice_init, chan_id, 100000, funds_result['psbt'])

    l2.daemon.wait_for_log(r'dev_disconnect: \-WIRE_SPLICE_ACK')
    l1.daemon.wait_for_log('Peer connection lost')
    with pytest.raises(RpcError, match='Splice command failed'):
        fut.result(TIMEOUT)

    # The channel is untouched, and a splice can be started again.
    del l2.daemon.opts['dev-disconnect']
    l2.restart()
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    wait_for(lambda: only_one(l1.rpc.listpeerchannels(l2.info['id'])['channels'])['state'] == 'CHANNELD_NORMAL')
    assert only_one(l1.rpc.listpeerchannels(l2.info['id'])['channels'])['peer_connected']

    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is False
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    result = l1.rpc.signpsbt(result['psbt'])
    l1.rpc.splice_signed(chan_id, result['signed_psbt'])

    bitcoind.generate_block(6, wait_for_mempool=1)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_init_fails_when_lightningd_stops_channeld(node_factory, bitcoind, executor):
    """splice_init returns an error when lightningd stops channeld itself
    (here a forced disconnect), and a later splice isn't refused as busy."""
    l1 = node_factory.get_node(options={'dev-no-reconnect': None},
                               may_reconnect=True)
    # l2's answer to the splice is lost.
    l2 = node_factory.get_node(disconnect=['$WIRE_SPLICE_ACK'],
                               options={'dev-no-reconnect': None},
                               may_reconnect=True)
    l1.openchannel(l2, 1000000)
    chan_id = l1.get_channel_id(l2)

    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    fut = executor.submit(l1.rpc.splice_init, chan_id, 100000, funds_result['psbt'])
    l2.daemon.wait_for_log(r'dev_disconnect: \$WIRE_SPLICE_ACK')

    l1.rpc.disconnect(l2.info['id'], force=True)
    with pytest.raises(RpcError, match='Splice command failed'):
        fut.result(TIMEOUT)

    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    wait_for(lambda: only_one(l1.rpc.listpeerchannels(l2.info['id'])['channels'])['peer_connected'])
    assert only_one(l1.rpc.listpeerchannels(l2.info['id'])['channels'])['state'] == 'CHANNELD_NORMAL'

    # The same splice goes through now.
    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is False
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    result = l1.rpc.signpsbt(result['psbt'])
    l1.rpc.splice_signed(chan_id, result['signed_psbt'])

    bitcoind.generate_block(6, wait_for_mempool=1)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


def splice_lost_sigs_nodes(node_factory, l1_opts=None, drops=1):
    """l1 signs a splice first, as it does when l2 adds more than l1 (a
    CLN peer adds nothing, so it signs first, and channeld waits for its
    tx_signatures before splice_update returns).  l1's tx_signatures are
    lost (the first `drops` times it sends them), so l2's never come."""
    # Dual open and splicing both use tx_sig messages. If we have dual
    # enabled, ignore the first one.
    disconnect = ['$WIRE_TX_SIGNATURES'] * drops
    if EXPERIMENTAL_DUAL_FUND:
        disconnect = ['=WIRE_TX_SIGNATURES'] + disconnect
    l1 = node_factory.get_node(disconnect=disconnect,
                               options=dict({'dev-no-reconnect': None,
                                             'dev-splice-sign-first': None},
                                            **(l1_opts or {})),
                               may_reconnect=True)
    l2 = node_factory.get_node(options={'dev-no-reconnect': None,
                                        'dev-splice-sign-second': None},
                               may_reconnect=True)
    l1.openchannel(l2, 1000000)
    return l1, l2


def splice_signed_without_their_sigs(l1, l2, executor):
    """l1 calls splice_signed: channeld saves our signatures, sends them
    (lost) and waits for l2's."""
    chan_id = l1.get_channel_id(l2)
    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is False
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    result = l1.rpc.signpsbt(result['psbt'])

    fut = executor.submit(l1.rpc.splice_signed, chan_id, result['signed_psbt'])
    l1.daemon.wait_for_logs([r'dev_disconnect: \$WIRE_TX_SIGNATURES',
                             'Splice: Awaiting signature message'])
    return fut


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_waits_through_disconnect(node_factory, bitcoind, executor):
    """A splice_signed whose signatures channeld has saved isn't failed when
    channeld goes before the peer's tx_signatures arrive: a reconnect resumes
    the splice, and our broadcast answers the command."""
    l1, l2 = splice_lost_sigs_nodes(node_factory)
    fut = splice_signed_without_their_sigs(l1, l2, executor)

    # l2 drops the connection: channeld goes, and the command still waits.
    l2.rpc.disconnect(l1.info['id'], force=True)
    wait_for(lambda: not only_one(l1.rpc.listpeerchannels(l2.info['id'])['channels'])['peer_connected'])
    time.sleep(1)
    assert not fut.done()
    assert bitcoind.rpc.getrawmempool() == []

    # The reconnect resumes the splice: l1 sends its tx_signatures again, l2
    # sends its own, and our broadcast answers the command.
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    txid = fut.result(TIMEOUT)['txid']
    assert txid in bitcoind.rpc.getrawmempool()

    bitcoind.generate_block(6, wait_for_mempool=txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


SPLICE_ABORT = 362
SPLICE_MAY_BE_COMMITTED = 364


def splice_signed_may_be_committed(fut, match):
    """splice_signed failed after saving our signatures: code 364, and the
    splice's txid in the data."""
    with pytest.raises(RpcError, match=match) as err:
        fut.result(TIMEOUT)
    assert err.value.error['code'] == SPLICE_MAY_BE_COMMITTED
    txid = err.value.error['data']['txid']
    assert ('the peer may hold our signatures for splice ' + txid
            + ', so it may still confirm') in err.value.error['message']
    return txid


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_sigs_wait_ends(node_factory, bitcoind, executor):
    """If the peer's tx_signatures don't come, that splice_signed fails
    splice-sigs-wait seconds after it saved our signatures, saying the
    splice may still confirm (and it does, when the peer reconnects).  The
    peer stays connected: the bound doesn't wait for channeld to go."""
    l1, l2 = splice_lost_sigs_nodes(node_factory,
                                    {'splice-sigs-wait': 5})
    fut = splice_signed_without_their_sigs(l1, l2, executor)

    txid = splice_signed_may_be_committed(
        fut, r"the peer's signatures have not come in the 5 seconds since"
        r" ours were saved")
    assert only_one(l1.rpc.listpeerchannels(l2.info['id'])['channels'])['peer_connected']
    assert bitcoind.rpc.getrawmempool() == []

    # The reconnect resumes the splice, and it confirms.
    l1.rpc.disconnect(l2.info['id'], force=True)
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    bitcoind.generate_block(6, wait_for_mempool=txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_retried_after_sigs_wait(node_factory, bitcoind, executor):
    """splice_signed retried after it failed with 364, while the peer's
    tx_signatures still haven't come, fails at once with 364 and the same
    txid, rather than wait and then fail as if the splice couldn't confirm:
    it still can, and does once the peer reconnects."""
    l1, l2 = splice_lost_sigs_nodes(node_factory, {'splice-sigs-wait': 5})
    chan_id = l1.get_channel_id(l2)
    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    signed_psbt = l1.rpc.signpsbt(result['psbt'])['signed_psbt']

    fut = executor.submit(l1.rpc.splice_signed, chan_id, signed_psbt)
    l1.daemon.wait_for_log(r'dev_disconnect: \$WIRE_TX_SIGNATURES')
    txid = splice_signed_may_be_committed(
        fut, r"the peer's signatures have not come in the 5 seconds")

    start = time.time()
    retry = executor.submit(l1.rpc.splice_signed, chan_id, signed_psbt)
    assert splice_signed_may_be_committed(
        retry, r"our signatures for it are already saved, and the peer's have"
        r" not come") == txid
    assert time.time() - start < 5

    # A disconnect doesn't change that, and the reconnect resumes the
    # splice, which confirms.
    l1.rpc.disconnect(l2.info['id'], force=True)
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    bitcoind.generate_block(6, wait_for_mempool=txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_sigs_wait_not_restarted(node_factory, bitcoind, executor):
    """The bound counts from when our signatures were saved: a disconnect
    and reconnect in between don't restart it."""
    # Our tx_signatures are lost again on the reconnect, so the splice
    # doesn't complete before the bound.
    l1, l2 = splice_lost_sigs_nodes(node_factory,
                                    {'splice-sigs-wait': 20}, drops=2)
    fut = splice_signed_without_their_sigs(l1, l2, executor)
    start = time.time()

    time.sleep(12)
    assert not fut.done()
    l1.rpc.disconnect(l2.info['id'], force=True)
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    l1.daemon.wait_for_log(r'dev_disconnect: \$WIRE_TX_SIGNATURES')

    # Restarted at the reconnect, it would end 32 seconds after the start.
    splice_signed_may_be_committed(fut, r"in the 20 seconds since ours were saved")
    assert time.time() - start < 28


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_fails_may_be_committed(node_factory, bitcoind, executor):
    """A failure no reconnect resumes from, with our signatures saved, says
    the peer may hold them, with code 364 and the txid."""
    l1, l2 = splice_lost_sigs_nodes(node_factory)
    fut = splice_signed_without_their_sigs(l1, l2, executor)

    l1.rpc.dev_fail(l2.info['id'])
    splice_signed_may_be_committed(fut, r'Failing due to dev-fail command')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_answered_by_chain(node_factory, bitcoind, executor):
    """We sign first, and the peer broadcasts the splice without sending us
    its tx_signatures: the splice on chain answers splice_signed."""
    disconnect = ['$WIRE_TX_SIGNATURES']
    if EXPERIMENTAL_DUAL_FUND:
        disconnect = ['=WIRE_TX_SIGNATURES'] + disconnect
    l1 = node_factory.get_node(options={'dev-splice-sign-first': None})
    l2 = node_factory.get_node(disconnect=disconnect,
                               options={'dev-splice-sign-second': None})
    l1.openchannel(l2, 1000000)

    chan_id = l1.get_channel_id(l2)
    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is False
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    result = l1.rpc.signpsbt(result['psbt'])

    fut = executor.submit(l1.rpc.splice_signed, chan_id, result['signed_psbt'])
    l2.daemon.wait_for_log(r'dev_disconnect: \$WIRE_TX_SIGNATURES')
    l1.daemon.wait_for_log('Splice: Awaiting signature message')

    # l2 broadcasts; l1 never sees its tx_signatures.
    wait_for(lambda: len(bitcoind.rpc.getrawmempool()) == 1)
    txid = bitcoind.rpc.getrawmempool()[0]
    time.sleep(1)
    assert not fut.done()

    bitcoind.generate_block(1, wait_for_mempool=txid)
    res = fut.result(TIMEOUT)
    assert res['txid'] == txid
    assert bitcoind.rpc.getrawtransaction(txid) == res['tx']


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_sigs_wait_zero(node_factory, bitcoind, executor):
    """splice-sigs-wait=0 means no limit, as before the option: splice_signed
    waits for the peer's tx_signatures however long they take."""
    l1, l2 = splice_lost_sigs_nodes(node_factory, {'splice-sigs-wait': 0})
    assert l1.rpc.listconfigs('splice-sigs-wait')['configs']['splice-sigs-wait']['value_int'] == 0
    fut = splice_signed_without_their_sigs(l1, l2, executor)

    # A wait of 0 seconds would have failed it straight away.
    time.sleep(5)
    assert not fut.done()

    # The reconnect resumes the splice, and our broadcast answers it.
    l1.rpc.disconnect(l2.info['id'], force=True)
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    txid = fut.result(TIMEOUT)['txid']
    bitcoind.generate_block(6, wait_for_mempool=txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


def failing_sendrawtransaction(r):
    return {'id': r['id'], 'result': None,
            'error': {'code': -26, 'message': 'min relay fee not met'}}


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_slow_broadcast(node_factory, bitcoind):
    """splice-sigs-wait bounds the wait for the peer's tx_signatures only:
    once they're in, splice_signed waits for our broadcast, however long it
    takes."""
    l1 = node_factory.get_node(options={'splice-sigs-wait': 3})
    l2 = node_factory.get_node()
    l1.openchannel(l2, 1000000)
    chan_id = l1.get_channel_id(l2)

    def slow_sendrawtransaction(r):
        time.sleep(6)
        try:
            return {'id': r['id'], 'error': None,
                    'result': bitcoind.rpc.sendrawtransaction(*r['params'])}
        except Exception as e:
            return {'id': r['id'], 'result': None,
                    'error': {'code': -26, 'message': str(e)}}

    l1.daemon.rpcproxy.mock_rpc('sendrawtransaction', slow_sendrawtransaction)

    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    result = l1.rpc.signpsbt(result['psbt'])

    start = time.time()
    txid = l1.rpc.splice_signed(chan_id, result['signed_psbt'])['txid']
    assert time.time() - start > 5
    l1.daemon.rpcproxy.mock_rpc('sendrawtransaction', None)

    bitcoind.generate_block(6, wait_for_mempool=txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
@pytest.mark.parametrize("drop", ['-', '+'])
def test_spliceout_peer_drops_at_tx_signatures(node_factory, bitcoind, drop):
    """spliceout, when the peer drops before sending its tx_signatures (-),
    or just after (+), so before splice_signed reaches channeld, fails with
    364 and the splice's txid: it needs none of our signatures but
    channeld's, so the reconnect finishes it, and it confirms."""
    disconnect = [drop + 'WIRE_TX_SIGNATURES']
    # A dual-funded open sends tx_signatures too.
    if EXPERIMENTAL_DUAL_FUND:
        disconnect = ['=WIRE_TX_SIGNATURES'] + disconnect
    l1, l2 = node_factory.line_graph(2, fundamount=1000000, wait_for_announce=True,
                                     opts=[{'may_reconnect': True},
                                           {'may_reconnect': True,
                                            'disconnect': disconnect}])
    chan_id = l1.get_channel_id(l2)

    with pytest.raises(RpcError, match=r'needs no more of our signatures and the next'
                       r' reconnect finishes it, so it may still confirm') as err:
        l1.rpc.spliceout(chan_id, "100000")
    assert err.value.error['code'] == SPLICE_MAY_BE_COMMITTED
    txid = err.value.error['data']['txid']

    bitcoind.generate_block(6, wait_for_mempool=txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_while_peer_reconnects(node_factory, bitcoind, executor):
    """The peer signs first and drops just after its tx_signatures, then
    reconnects but is slow to send its channel_reestablish, so splice_signed
    reaches channeld, which refuses it as the reconnect resumes the splice,
    or once it has finished it: the splice needs none of the user's
    signatures, so channeld finishes it without them.  splice_signed fails
    with 364 and the splice's txid, not 358, and the splice confirms.  Run
    again once the splice has locked in, it says so, with the txid."""
    disconnect = ['+WIRE_TX_SIGNATURES']
    # A dual-funded open sends tx_signatures too.
    if EXPERIMENTAL_DUAL_FUND:
        disconnect = ['=WIRE_TX_SIGNATURES'] + disconnect
    l1, l2 = node_factory.line_graph(2, fundamount=1000000, wait_for_announce=True,
                                     opts=[{'may_reconnect': True,
                                            'dev-no-reconnect': None},
                                           {'may_reconnect': True,
                                            'dev-no-reconnect': None,
                                            'disconnect': disconnect}])
    chan_id = l1.get_channel_id(l2)

    # A splice-out needs none of l1's wallet signatures, and l2 signs first.
    funds = l1.rpc.addpsbtoutput(100000)
    result = l1.rpc.splice_init(chan_id, -105801, funds['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    psbt = result['psbt']

    l2.daemon.wait_for_log(r'dev_disconnect: \+WIRE_TX_SIGNATURES')
    for n, peer in ((l1, l2), (l2, l1)):
        wait_for(lambda: not only_one(n.rpc.listpeerchannels(peer.info['id'])['channels'])['peer_connected'])

    # l2's lightningd stopped: its connectd takes the connection, but
    # nothing sends l2's channel_reestablish.
    os.kill(l2.daemon.proc.pid, signal.SIGSTOP)
    try:
        l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
        wait_for(lambda: only_one(l1.rpc.listpeerchannels(l2.info['id'])['channels']).get('owner') == 'channeld')
        fut = executor.submit(l1.rpc.splice_signed, chan_id, psbt)
        l1.daemon.wait_for_log(r'Sending splice_signed for splice [0-9a-f]{64} to channeld')
    finally:
        os.kill(l2.daemon.proc.pid, signal.SIGCONT)

    with pytest.raises(RpcError, match=r'so it may still confirm') as err:
        fut.result(TIMEOUT)
    assert err.value.error['code'] == SPLICE_MAY_BE_COMMITTED
    txid = err.value.error['data']['txid']

    bitcoind.generate_block(6, wait_for_mempool=txid)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')

    # Once it has locked in, splice_signed says so, with its txid.
    with pytest.raises(RpcError, match=r'has already locked in') as err:
        l1.rpc.splice_signed(chan_id, psbt)
    assert err.value.error['code'] == SPLICE_MAY_BE_COMMITTED
    assert err.value.error['data']['txid'] == txid


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_retried_after_broadcast_fails(node_factory, bitcoind):
    """splice_signed retried after its broadcast failed fails at once with
    364, the txid and the signed psbt, as it did, rather than with 358; and
    so it does with an RBF negotiated since, rather than with 363."""
    l1, l2 = node_factory.line_graph(2, fundamount=1000000, wait_for_announce=True)
    chan_id = l1.get_channel_id(l2)
    for n in (l1, l2):
        n.daemon.rpcproxy.mock_rpc('sendrawtransaction',
                                   failing_sendrawtransaction)

    funds_result = l1.rpc.addpsbtoutput(100000)
    result = l1.rpc.splice_init(chan_id, -105801, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    signed_psbt = result['psbt']
    with pytest.raises(RpcError, match=r'error broadcasting it') as err:
        l1.rpc.splice_signed(chan_id, signed_psbt)
    first = err.value.error['data']

    def retry():
        with pytest.raises(RpcError, match=r"both sides' signatures for it are"
                           r" already saved") as err:
            l1.rpc.splice_signed(chan_id, signed_psbt)
        assert err.value.error['code'] == SPLICE_MAY_BE_COMMITTED
        data = err.value.error['data']
        assert data['txid'] == first['txid']
        psbt_v0 = l1.rpc.setpsbtversion(data['psbt'], 0)['psbt']
        assert bitcoind.rpc.decodepsbt(psbt_v0)['tx']['txid'] == first['txid']

    retry()

    funds_result = l1.rpc.addpsbtoutput(100000)
    result = l1.rpc.splice_init(chan_id, -111722, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    retry()


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_broadcast_fails(node_factory, bitcoind):
    """If broadcasting the splice fails, splice_signed fails with 364, since
    the peer holds our signatures, and its data has the signed splice, so it
    can be broadcast by hand."""
    l1 = node_factory.get_node()
    l2 = node_factory.get_node()
    l1.openchannel(l2, 1000000)
    chan_id = l1.get_channel_id(l2)

    # Both nodes broadcast the splice once it's signed: neither gets it out.
    for n in (l1, l2):
        n.daemon.rpcproxy.mock_rpc('sendrawtransaction',
                                   failing_sendrawtransaction)

    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is False
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    result = l1.rpc.signpsbt(result['psbt'])

    with pytest.raises(RpcError, match=r'error broadcasting it') as err:
        l1.rpc.splice_signed(chan_id, result['signed_psbt'])
    assert err.value.error['code'] == SPLICE_MAY_BE_COMMITTED
    data = err.value.error['data']
    assert bitcoind.rpc.decoderawtransaction(data['tx'])['txid'] == data['txid']
    psbt_v0 = l1.rpc.setpsbtversion(data['psbt'], 0)['psbt']
    assert bitcoind.rpc.decodepsbt(psbt_v0)['tx']['txid'] == data['txid']
    assert bitcoind.rpc.getrawmempool() == []

    # Broadcast by hand, the splice confirms.
    for n in (l1, l2):
        n.daemon.rpcproxy.mock_rpc('sendrawtransaction', None)
    bitcoind.rpc.sendrawtransaction(data['tx'])
    bitcoind.generate_block(6, wait_for_mempool=data['txid'])
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    l2.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_signed_peer_aborts_after_warning(node_factory, bitcoind, executor):
    """We sign first, and the peer answers with a warning, which ends our
    wait for its tx_signatures, then with tx_abort, which reaches us outside
    the negotiation.  The peer holds our signatures, so we refuse the abort
    (failing the channel, as within a negotiation), keep the inflight, and
    splice_signed fails with 364, not 362."""
    l1 = node_factory.get_node(options={'dev-splice-sign-first': None},
                               allow_warning=True)
    l2 = node_factory.get_node(options={'dev-splice-sign-second': None,
                                        'dev-splice-warn-instead-of-sigs': None,
                                        'dev-splice-abort-instead-of-sigs': None},
                               allow_warning=True)
    l1.openchannel(l2, 1000000)

    chan_id = l1.get_channel_id(l2)
    funds_result = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    result = l1.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is False
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    result = l1.rpc.signpsbt(result['psbt'])

    fut = executor.submit(l1.rpc.splice_signed, chan_id, result['signed_psbt'])
    l1.daemon.wait_for_log(r'Received WARNING .*dev-splice-abort-instead-of-sigs')
    splice_signed_may_be_committed(fut, r'tx_abort is not allowed after I have'
                                   r' sent my signature')
    assert l1.db_query("SELECT count(*) as c FROM channel_funding_inflights;")[0]['c'] == 1
    # The channel is failed, rather than the splice dropped.
    l1.daemon.wait_for_log(r'Peer permanent failure in CHANNELD_AWAITING_SPLICE:'
                           r' channeld: sent tx_abort is not allowed')
    wait_for(lambda: only_one(l1.rpc.listpeerchannels()['channels'])['state'] == 'AWAITING_UNILATERAL')


def splice_peer_aborts_before_signing_first(node_factory, bitcoind, executor,
                                            warn):
    """l2 starts a splice and should sign first, but sends tx_abort instead
    of its tx_signatures: within the negotiation, or after a warning (warn),
    which ends l1's wait for them, so the tx_abort reaches l1 outside it.  l1
    signs second, so none of its signatures went out: it takes the abort,
    rather than failing the channel as if they had, and both drop the
    splice."""
    l2_opts = {'dev-splice-sign-first': None,
               'dev-splice-abort-instead-of-sigs': None}
    if warn:
        l2_opts['dev-splice-warn-instead-of-sigs'] = None
    l1 = node_factory.get_node(options={'dev-splice-sign-second': None},
                               allow_warning=True)
    l2 = node_factory.get_node(options=l2_opts, allow_warning=True)
    l2.openchannel(l1, 1000000)

    chan_id = l2.get_channel_id(l1)
    funds_result = l2.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    result = l2.rpc.splice_init(chan_id, 100000, funds_result['psbt'])
    result = l2.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is False
    result = l2.rpc.splice_update(chan_id, result['psbt'])
    assert result['commitments_secured'] is True
    result = l2.rpc.signpsbt(result['psbt'])

    fut = executor.submit(l2.rpc.splice_signed, chan_id, result['signed_psbt'])
    if warn:
        l1.daemon.wait_for_log(r'Received WARNING .*dev-splice-abort-instead-of-sigs')
    l1.daemon.wait_for_log(r'Peer initiated tx_abort for reason: .*dev-splice-abort-instead-of-sigs')
    l1.daemon.wait_for_log(r'Restarting channeld after tx_abort')
    assert not l1.daemon.is_in_log(r'tx_abort is not allowed')
    # The abort deleted the splice l2 signed, and none of its signatures
    # went out, so it can't confirm: 362, not 364.
    with pytest.raises(RpcError) as err:
        fut.result(TIMEOUT)
    assert err.value.error['code'] == SPLICE_ABORT
    assert bitcoind.rpc.getrawmempool() == []

    # l2 takes l1's tx_abort as the ack of its own, not as a new one to
    # ack: a second tx_abort would reach l1's restarted channeld, and
    # connectd would force that one closed.
    l2.daemon.wait_for_log(r'We got TX_ABORT ack')
    l2.daemon.wait_for_log(r'Restarting channeld after tx_abort')
    assert not l2.daemon.is_in_log(r'Send ack of tx_abort')
    for n in (l1, l2):
        wait_for(lambda: only_one(n.rpc.listpeerchannels()['channels'])['peer_connected'])
        assert only_one(n.rpc.listpeerchannels()['channels'])['state'] == 'CHANNELD_NORMAL'
    # Neither side's signatures went out, so both drop the splice: if l1
    # kept it, its next commitment_signed would not match l2's.
    for n in (l1, l2):
        assert n.db_query("SELECT count(*) as c FROM channel_funding_inflights;")[0]['c'] == 0
    l2.rpc.xpay(l1.rpc.invoice(10000, 'after-abort', 'after-abort')['bolt11'])
    assert not l1.daemon.is_in_log(r'Activating for message WIRE_TX_ABORT')


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_peer_aborts_instead_of_signing_first(node_factory, bitcoind, executor):
    """The peer should sign first, and sends tx_abort instead of its
    tx_signatures, within the negotiation."""
    splice_peer_aborts_before_signing_first(node_factory, bitcoind, executor,
                                            warn=False)


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_peer_aborts_before_signing_first(node_factory, bitcoind, executor):
    """The peer should sign first, and answers with a warning and then
    tx_abort, which reaches us outside the negotiation."""
    splice_peer_aborts_before_signing_first(node_factory, bitcoind, executor,
                                            warn=True)
