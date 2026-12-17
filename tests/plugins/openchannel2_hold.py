#!/usr/bin/env python3
"""Holds each openchannel2 hook call until the file named by
--openchannel2-hold-file exists, then lets the open go on.
"""
from pyln.client import Plugin
import os
import time

plugin = Plugin()


@plugin.hook('openchannel2')
def on_openchannel2(openchannel2, plugin, **kwargs):
    path = plugin.get_option('openchannel2-hold-file')
    plugin.log('Holding openchannel2 until {} exists'.format(path))
    while not os.path.exists(path):
        time.sleep(0.1)
    return {'result': 'continue'}


plugin.add_option('openchannel2-hold-file', None, 'Hold openchannel2 until this file exists.')
plugin.run()
