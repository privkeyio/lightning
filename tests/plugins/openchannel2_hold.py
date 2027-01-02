#!/usr/bin/env python3
"""Holds each openchannel2 hook call until the file named by
--openchannel2-hold-file exists, then lets the open go on.  If it doesn't
exist within --openchannel2-hold-timeout seconds, rejects the open instead,
so a test which never creates it fails rather than hangs.
"""
from pyln.client import Plugin
import os
import time

plugin = Plugin()


@plugin.hook('openchannel2')
def on_openchannel2(openchannel2, plugin, **kwargs):
    path = plugin.get_option('openchannel2-hold-file')
    timeout = plugin.get_option('openchannel2-hold-timeout')
    plugin.log('Holding openchannel2 until {} exists'.format(path))
    deadline = time.monotonic() + timeout
    while not os.path.exists(path):
        if time.monotonic() > deadline:
            msg = 'Gave up holding openchannel2: {} not there after {} seconds'.format(path, timeout)
            plugin.log(msg, level='warn')
            return {'result': 'reject', 'error_message': msg}
        time.sleep(0.1)
    return {'result': 'continue'}


plugin.add_option('openchannel2-hold-file', None, 'Hold openchannel2 until this file exists.')
plugin.add_option('openchannel2-hold-timeout', 60,
                  'Reject the open if the file is not there after this many seconds.',
                  opt_type='int')
plugin.run()
