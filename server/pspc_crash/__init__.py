# SPDX-License-Identifier: GPL-2.0-or-later
"""PSPC Crash: the collector for crash reports sent by opted-in PSPC installations.

Reports are untrusted data. They are stored as files under generated IDs with metadata in SQLite,
validated and rate-limited on upload, and never exposed through a public read route. Standard
library only (Python 3.9+).
"""

__version__ = '1.0'
