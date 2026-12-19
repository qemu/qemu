# SPDX-License-Identifier: GPL-2.0-or-later
#
# Copyright 2024 Red Hat, Inc.
#
# This work is licensed under the terms of the GNU GPL, version 2 or
# later.  See the COPYING file in the top-level directory.
'''
Test utilities for fetching & caching assets
'''

import hashlib
import logging
import os
import stat
import sys
import time
import unittest
import urllib.request
from time import sleep
from pathlib import Path
from urllib.error import HTTPError, URLError

try:
    from tqdm import tqdm
except:
    tqdm = None


class AssetError(Exception):
    '''This exception will be raised if an asset is not usable'''
    def __init__(self, asset, msg, transient=False):
        self.url = asset.url
        self.msg = msg
        self.transient = transient

    def __str__(self):
        return f"{self.url}: {self.msg}"


class Asset:
    '''
    This class is used to represent an asset that gets downloaded from
    the internet and will be stored in the local asset cache.
    Instances of this class must be declared as class level variables
    starting with a name "ASSET_". This enables the pre-caching logic
    to easily find all referenced assets and download them prior to
    execution of the tests.
    '''
    def __init__(self, url, hashsum):
        self.url = url
        self.hash = hashsum
        cache_dir_env = os.getenv('QEMU_TEST_CACHE_DIR')
        if cache_dir_env:
            self.cache_dir = Path(cache_dir_env, "download")
        else:
            self.cache_dir = Path(Path("~").expanduser(),
                                  ".cache", "qemu", "download")
        self.cache_file = Path(self.cache_dir, hashsum)
        self.log = logging.getLogger('qemu-test')

    def __repr__(self):
        return f"Asset: url={self.url} hash={self.hash} cache={self.cache_file}"

    def __str__(self):
        return str(self.cache_file)

    def _check(self, cache_file):
        if self.hash is None:
            return True
        if len(self.hash) == 64:
            hl = hashlib.sha256()
        else:
            raise AssetError(self, "unsupported hash type")

        # Calculate the hash of the file:
        with open(cache_file, 'rb') as file:
            while True:
                chunk = file.read(1 << 20)
                if not chunk:
                    break
                hl.update(chunk)

        return self.hash == hl.hexdigest()

    def valid(self):
        '''Check whether the file exists in the cache and has the right hash'''
        if os.getenv("QEMU_TEST_REFRESH_CACHE", None) is not None:
            self.log.info("Force refresh of asset %s", self.url)
            return False

        return self.cache_file.exists() and self._check(self.cache_file)

    def fetchable(self):
        '''Check whether we are allowed to download assets from the internet'''
        return not os.environ.get("QEMU_TEST_NO_DOWNLOAD", False)

    def available(self):
        '''Check whether the asset is either in the cache or fetchable'''
        return self.valid() or self.fetchable()

    def _wait_for_other_download(self, tmp_cache_file):
        # Another thread already seems to download the asset, so wait until
        # it is done, while also checking the size to see whether it is stuck
        try:
            current_size = tmp_cache_file.stat().st_size
            new_size = current_size
        except:
            if os.path.exists(self.cache_file):
                return True
            raise AssetError(
                self, f"Other thread failed download to {tmp_cache_file}",
                transient=True)
        waittime = lastchange = 600
        while waittime > 0:
            sleep(1)
            waittime -= 1
            try:
                new_size = tmp_cache_file.stat().st_size
            except:
                if os.path.exists(self.cache_file):
                    return True
                raise AssetError(
                    self, f"Other thread failed download to {tmp_cache_file}",
                    transient=True)
            if new_size != current_size:
                lastchange = waittime
                current_size = new_size
            elif lastchange - waittime > 90:
                return False

        self.log.debug("Time out while waiting for %s!", tmp_cache_file)
        raise AssetError(f"Time out while waiting for {tmp_cache_file}",
                         transient=True)

    def _save_time_stamp(self):
        '''
        Update the time stamp of the asset in the cache. Unfortunately, we
        cannot use the modification or access time of the asset file itself,
        since e.g. the functional jobs in the gitlab CI reload the files
        from the gitlab cache and thus always have recent file time stamps,
        so we have to save our asset time stamp to a separate file instead.
        '''
        self.cache_file.with_suffix(".stamp").write_text(f"{int(time.time())}")

    def _try_to_fetch(self, tmp_cache_file):
        def copyfileprog(prg, src, dst):
            rd = src.read
            wr = dst.write
            while buf := rd(256 * 1024):
                wr(buf)
                if prg is not None:
                    prg.update(len(buf))

        for _retries in range(3):
            try:
                with tmp_cache_file.open("xb") as dst:
                    req = urllib.request.Request(
                        self.url,
                        headers={
                            # Workaround Anubis challenge which some sites
                            # trigger when Accept is missing:
                            #  https://github.com/TecharoHQ/anubis/issues/1346
                            "Accept": "*/*",
                        }
                    )
                    with urllib.request.urlopen(req) as resp:
                        length_hdr = resp.headers.get("Content-Length")
                        verbose = os.environ.get("QEMU_TEST_VERBOSE", False)
                        if tqdm is not None and verbose:
                            args = {
                                "desc": os.path.basename(self.url)
                            }
                            if length_hdr is not None:
                                args["total"] = int(length_hdr)
                            prg = tqdm(**args)
                            try:
                                copyfileprog(prg, resp, dst)
                            finally:
                                prg.close()
                        else:
                            copyfileprog(None, resp, dst)

                # Verify downloaded file size against length metadata, if
                # available.
                if length_hdr is not None:
                    length = int(length_hdr)
                    fsize = tmp_cache_file.stat().st_size
                    if fsize != length:
                        self.log.error("Unable to download %s: "
                                       "connection closed before "
                                       "transfer complete (%d/%d)",
                                       self.url, fsize, length)
                        tmp_cache_file.unlink()
                        continue
                break
            except FileExistsError:
                self.log.debug("%s already exists, "
                               "waiting for other thread to finish...",
                               tmp_cache_file)
                if self._wait_for_other_download(tmp_cache_file):
                    return True
                self.log.debug("%s seems to be stale, "
                               "deleting and retrying download...",
                               tmp_cache_file)
                tmp_cache_file.unlink()
                continue
            except HTTPError as e:
                tmp_cache_file.unlink()
                self.log.error("Unable to download %s: HTTP error %d",
                               self.url, e.code)
                # Treat 404 as fatal, since it is highly likely to
                # indicate a broken test rather than a transient
                # server or networking problem
                if e.code == 404:
                    raise AssetError(self, "Unable to download: "
                                     f"HTTP error {e.code}") from e
                continue
            except URLError as e:
                # This is typically a network/service level error
                # eg urlopen error [Errno 110] Connection timed out>
                tmp_cache_file.unlink()
                self.log.error("Unable to download %s: URL error %s",
                               self.url, e.reason)
                raise AssetError(self,
                                 f"Unable to download: URL error{e.reason}",
                                 transient=True) from e
            except ConnectionError as e:
                # A socket connection failure, such as dropped conn
                # or refused conn
                tmp_cache_file.unlink()
                self.log.error("Unable to download %s: Connection error %s",
                               self.url, e)
                continue
            except Exception as e:
                tmp_cache_file.unlink()
                raise AssetError(self, f"Unable to download: {e}",
                                 transient=True) from e
        return False

    def fetch(self):
        '''Download the asset from the internet'''
        if not self.cache_dir.exists():
            self.cache_dir.mkdir(parents=True, exist_ok=True)

        if self.valid():
            self.log.debug("Using cached asset %s for %s",
                           self.cache_file, self.url)
            self._save_time_stamp()
            return str(self.cache_file)

        if not self.fetchable():
            raise AssetError(self,
                             "Asset cache is invalid and downloads disabled")

        self.log.info("Downloading %s to %s...", self.url, self.cache_file)
        tmp_cache_file = self.cache_file.with_suffix(".download")

        try:
            if self._try_to_fetch(tmp_cache_file):
                return str(self.cache_file)
        except KeyboardInterrupt:
            tmp_cache_file.unlink()
            raise

        if not os.path.exists(tmp_cache_file):
            raise AssetError(self, "Download retries exceeded", transient=True)

        try:
            # Set these just for informational purposes. Note that
            # setxattr is Linux-only; as this is only informational
            # we can simply skip it on other platforms.
            if hasattr(os, "setxattr"):
                os.setxattr(str(tmp_cache_file), "user.qemu-asset-url",
                            self.url.encode('utf8'))
                os.setxattr(str(tmp_cache_file), "user.qemu-asset-hash",
                            self.hash.encode('utf8'))
        except OSError as e:
            self.log.debug("Unable to set xattr on %s: %s", tmp_cache_file, e)

        if not self._check(tmp_cache_file):
            # Open in binary mode in case the file is binary
            # content that can't decode as valid utf-8
            with open(tmp_cache_file, mode='rb') as fh:
                f = fh.read(10*1024)
                if "anubis".encode() in f:
                    tmp_cache_file.unlink()
                    raise AssetError(self,
                                     f"Got Anubis challenge instead of content",
                                     transient=True)
            tmp_cache_file.unlink()
            raise AssetError(self, f"Hash does not match {self.hash}")
        tmp_cache_file.replace(self.cache_file)
        self._save_time_stamp()
        # Remove write perms to stop tests accidentally modifying them
        os.chmod(self.cache_file, stat.S_IRUSR | stat.S_IRGRP)

        self.log.info("Cached %s at %s", self.url, self.cache_file)
        return str(self.cache_file)

    @staticmethod
    def precache_test(test, done):
        '''
        Look for variables starting with "ASSET_" and try to fetch the asset
        that is specified there.
        '''
        if test.__class__ in done:
            return
        log = logging.getLogger('qemu-test')
        log.setLevel(logging.DEBUG)
        handler = logging.StreamHandler(sys.stdout)
        handler.setLevel(logging.DEBUG)
        formatter = logging.Formatter(
            '%(asctime)s - %(name)s - %(levelname)s - %(message)s')
        handler.setFormatter(formatter)
        log.addHandler(handler)
        for name, asset in vars(test.__class__).items():
            if name.startswith("ASSET_") and isinstance(asset, Asset):
                try:
                    asset.fetch()
                except AssetError as e:
                    if not e.transient:
                        raise
                    log.error("%s: skipping asset precache", e)

        done[test.__class__] = True
        log.removeHandler(handler)

    @staticmethod
    def precache_suite(suite, done):
        '''
        Iterate through all tests/suites in a suite and precache their assets
        '''
        for test in suite:
            if isinstance(test, unittest.TestSuite):
                Asset.precache_suite(test, done)
            elif isinstance(test, unittest.TestCase):
                Asset.precache_test(test, done)

    @staticmethod
    def precache_suites(path, cache_tstamp):
        '''
        Get the available test suite and precache their assets
        '''
        loader = unittest.loader.defaultTestLoader
        tests = loader.loadTestsFromNames([path], None)

        Asset.precache_suite(tests, {})
        Path(cache_tstamp).touch()
