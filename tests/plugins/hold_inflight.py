#!/usr/bin/env python3
"""Plugin which blocks lightningd as it saves a funding attempt, for as long as
the file given by `hold-inflight` exists."""
from pyln.client import Plugin
import os
import time

plugin = Plugin()


@plugin.init()
def init(configuration, options, plugin):
    plugin.hold = options['hold-inflight']


@plugin.hook('db_write')
def db_write(plugin, writes, **kwargs):
    if any('INSERT INTO channel_funding_inflights' in w for w in writes):
        while os.path.exists(plugin.hold):
            time.sleep(0.1)
    return {"result": "continue"}


plugin.add_option('hold-inflight', '', 'Block while this file exists')
plugin.run()
