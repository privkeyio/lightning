from fixtures import *  # noqa: F401,F403
from bitcoin.rpc import RawProxy
from pyln.testing.utils import TIMEOUT
import os
import pytest
import threading
import unittest
from utils import TEST_NETWORK, only_one, wait_for


def _slow_rpc(bitcoind, slow_param, release):
    def mock(r):
        brpc = RawProxy(btc_conf_file=os.path.join(bitcoind.bitcoin_dir, 'bitcoin.conf'))
        if r['params'][0] == slow_param:
            release.wait(TIMEOUT)
        return {"result": brpc._call(r['method'], *r['params']),
                "error": None,
                "id": r['id']}
    return mock


@pytest.mark.openchannel('v1')
@pytest.mark.openchannel('v2')
@unittest.skipIf(TEST_NETWORK != 'regtest', 'elementsd doesnt yet support PSBT features we need')
def test_splice_lock_during_restart_rescan(node_factory, bitcoind):
    """l1 sent splice_locked but never got l2's.  On restart the splice
    locks at the reestablish while the rescan is still behind the old
    funding block. Replaying that block must not move the scid back."""
    l1, l2 = node_factory.line_graph(2, fundamount=1000000, wait_for_announce=True,
                                     opts=[{'may_reconnect': True,
                                            'dev-no-reconnect': None,
                                            'rescan': 40},
                                           {'may_reconnect': True,
                                            'dev-no-reconnect': None,
                                            'disconnect': ['-WIRE_SPLICE_LOCKED']}])
    chan_id = l1.get_channel_id(l2)
    old_scid = only_one(l1.rpc.listpeerchannels()['channels'])['short_channel_id']
    old_height = int(old_scid.split('x')[0])

    funds = l1.rpc.fundpsbt("107527sat", 0, 0, excess_as_change=True)
    result = l1.rpc.splice_init(chan_id, 100000, funds['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    result = l1.rpc.splice_update(chan_id, result['psbt'])
    result = l1.rpc.signpsbt(result['psbt'])
    l1.rpc.splice_signed(chan_id, result['signed_psbt'])

    # l2 sees the locking block only after l1 has sent its splice_locked,
    # and then drops the connection instead of sending its own.
    release_l2 = threading.Event()
    lock_height = bitcoind.rpc.getblockcount() + 1
    l2.daemon.rpcproxy.mock_rpc('getblockhash', _slow_rpc(bitcoind, lock_height, release_l2))
    bitcoind.generate_block(1, wait_for_mempool=1)
    l1.daemon.wait_for_log(r'peer_out WIRE_SPLICE_LOCKED')
    release_l2.set()
    l2.daemon.wait_for_log(r'dev_disconnect: -WIRE_SPLICE_LOCKED')
    assert not l1.daemon.is_in_log(r'mutual splice_locked')
    l1.daemon.kill()

    # Hold l1's rescan before the old funding block until the splice locks.
    release_l1 = threading.Event()
    old_hash = bitcoind.rpc.getblockhash(old_height)
    l1.daemon.rpcproxy.mock_rpc('getblock', _slow_rpc(bitcoind, old_hash, release_l1))
    del l1.daemon.opts['dev-no-reconnect']
    l1.start(wait_for_bitcoind_sync=False)
    l1.rpc.connect(l2.info['id'], 'localhost', l2.port)
    l1.daemon.wait_for_log(r'CHANNELD_AWAITING_SPLICE to CHANNELD_NORMAL')
    new_scid = only_one(l1.rpc.listpeerchannels()['channels'])['short_channel_id']
    assert new_scid != old_scid

    release_l1.set()
    wait_for(lambda: l1.rpc.getinfo()['blockheight'] == bitcoind.rpc.getblockcount())
    assert only_one(l1.rpc.listpeerchannels()['channels'])['short_channel_id'] == new_scid
    assert only_one(l1.rpc.listpeerchannels()['channels'])['state'] == 'CHANNELD_NORMAL'
    assert not l1.daemon.is_in_log(r'Ignoring earlier funding output')
