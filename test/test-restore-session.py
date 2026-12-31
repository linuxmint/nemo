#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the built binaries with a private display, bus, settings and home."""

import errno
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest

from gi.repository import Gio, GLib

RESTORE = '--restore-last-session'
FORMAT = '(ia(biia(ias)))'
FM = 'org.freedesktop.FileManager1'
NEMO, DESKTOP = map(os.path.abspath, sys.argv[1:3])


def run(*args):
    return subprocess.check_output(args, text=True, timeout=10).strip()


def isolated():
    home = tempfile.mkdtemp(prefix='nemo-session-')
    try:
        root = Path(home)
        env = os.environ.copy()
        for key in ('SESSION_MANAGER', 'NEMO_PERSIST', 'DESKTOP_AUTOSTART_ID',
                    'DBUS_SESSION_BUS_ADDRESS', 'WAYLAND_DISPLAY'):
            env.pop(key, None)
        env.update(HOME=home, XDG_CURRENT_DESKTOP='X-Cinnamon', XDG_CONFIG_HOME=home + '/config',
                   XDG_CACHE_HOME=home + '/cache', XDG_DATA_HOME=home + '/data',
                   XDG_RUNTIME_DIR=home + '/runtime', XDG_STATE_HOME=home + '/state',
                   GSETTINGS_BACKEND='keyfile',
                   GSETTINGS_SCHEMA_DIR=home, GDK_BACKEND='x11', NO_AT_BRIDGE='1')
        (root / 'runtime').mkdir(mode=0o700)
        schema = Path(__file__).resolve().parents[1] / 'libnemo-private/org.nemo.gschema.xml'
        shutil.copy(schema, root)
        run('glib-compile-schemas', home)
        return subprocess.call(['xvfb-run', '-a', 'dbus-run-session', '--',
                                sys.executable, __file__, NEMO, DESKTOP, home], env=env)
    finally:
        # Bus-activated services may finish writing after dbus-run-session exits.
        for attempt in range(5):
            try:
                shutil.rmtree(home)
                break
            except OSError as error:
                if error.errno not in (errno.ENOTEMPTY, errno.ENOENT) or attempt == 4:
                    raise
                time.sleep(0.05)


def single(*tabs):
    return False, 0, 0, [(0, list(tabs))]


class SessionTest(unittest.TestCase):
    def setUp(self):
        self.home = Path.home()
        self.assertEqual(str(self.home), sys.argv[3])
        self.assertTrue(self.home.name.startswith('nemo-session-'))
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION)
        self.assertFalse(self.owner('org.Nemo'))
        self.assertFalse(self.owner(FM))
        self.file = self.home / 'config/nemo/last-session'
        self.file.parent.mkdir(parents=True, exist_ok=True)
        self.file.unlink(missing_ok=True)
        paths = [self.home / name for name in ('a space', 'b', 'café')]
        for path in paths:
            path.mkdir(exist_ok=True)
        self.a, self.b, self.c = [path.as_uri() for path in paths]
        self.pref('restore-tabs-on-startup', 'false')
        self.pref('start-with-dual-pane', 'false')

    def owner(self, name):
        try:
            return self.bus.call_sync('org.freedesktop.DBus', '/org/freedesktop/DBus',
                                      'org.freedesktop.DBus', 'GetConnectionUnixProcessID',
                                      GLib.Variant('(s)', (name,)), None,
                                      Gio.DBusCallFlags.NONE, 2000, None).unpack()[0]
        except GLib.Error as error:
            if 'NameHasNoOwner' not in error.message:
                raise
            return None

    def pref(self, key, value):
        run('gsettings', 'set', 'org.nemo.preferences', key, value)

    def wait(self, check, description):
        deadline = time.monotonic() + 15
        context = GLib.MainContext.default()
        while time.monotonic() < deadline:
            while context.pending():
                context.iteration(False)
            if check():
                return
            time.sleep(0.04)
        self.fail(f'Timed out waiting for {description}. Session: {self.read()}')

    def read(self):
        if self.file.exists():
            return GLib.Variant.parse(GLib.VariantType.new(FORMAT),
                                      self.file.read_text(), None, None).unpack()

    def seed(self, windows):
        self.file.write_text(GLib.Variant(FORMAT, (1, windows)).print_(False))
        self.file.chmod(0o600)

    def expect(self, windows):
        self.wait(lambda: self.read() == (1, windows), str(windows))

    def start(self, *args, count=1, stderr=None):
        self.browser = subprocess.Popen([NEMO, *args], stderr=stderr,
                                        env=dict(os.environ, G_DEBUG='fatal-criticals'))
        self.addCleanup(self.stop, self.browser)
        self.wait(lambda: self.owner('org.Nemo') == self.browser.pid, 'browser registration')
        return self.windows(count)

    def windows(self, count):
        def ready():
            nonlocal visible
            visible = self.visible_windows()
            return len(visible) == count

        visible = []
        self.wait(ready, f'{count} browser windows')
        return visible

    def visible_windows(self):
        self.assertIsNone(self.browser.poll(), 'Browser exited early')
        result = subprocess.run(['xdotool', 'search', '--onlyvisible', '--pid',
                                 str(self.browser.pid)], text=True, capture_output=True, timeout=5)
        return result.stdout.splitlines()

    def key(self, window, key):
        run('xdotool', 'windowfocus', '--sync', window, 'key', '--clearmodifiers', key)

    def stop(self, process):
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)

    def quit(self):
        run(NEMO, '--quit')
        self.assertEqual(self.browser.wait(timeout=8), 0)

    def test_round_trip(self):
        self.assertIn(RESTORE, run(NEMO, '--help'))
        first, = self.start('--tabs', self.a, self.b, self.a)
        self.expect([single(self.a, self.b, self.a)])
        self.assertEqual(self.file.stat().st_mode & 0o777, 0o600)
        # A reader holding the old file must see the complete old session.
        with self.file.open('rb') as previous:
            contents = previous.read()
            self.key(first, 'alt+2')
            self.expect([(False, 0, 0, [(1, [self.a, self.b, self.a])])])
            previous.seek(0)
            self.assertEqual(previous.read(), contents)
        self.key(first, 'F3')
        self.wait(lambda: len(self.read()[1][0][3]) == 2, 'split')
        self.key(first, 'ctrl+t')
        self.wait(lambda: len(self.read()[1][0][3][1][1]) == 2, 'second right tab')
        self.key(first, 'F6')
        self.wait(lambda: self.read()[1][0][2] == 0, 'first pane selected')
        split = self.read()[1][0]
        self.assertGreater(split[1], 0)
        self.assertEqual(split[3], [(1, [self.a, self.b, self.a]), (1, [self.b, self.b])])
        run(NEMO, self.c, self.c)
        original = [split, single(self.c), single(self.c)]
        self.expect(original)
        self.quit()
        self.expect(original)
        for crash in (True, False):
            existing = self.start(RESTORE, count=3)
            run(NEMO, RESTORE)
            # Force a fresh serialization. Reading an unchanged input file
            # alone would not show what actually opened.
            run(NEMO, self.b)
            self.expect(original + [single(self.b)])
            new_window, = set(self.windows(4)) - set(existing)
            self.key(new_window, 'ctrl+w')
            self.expect(original)
            if crash:
                self.stop(self.browser)
            else:
                self.quit()

    def test_edits(self):
        window, = self.start('--tabs', self.a, self.b)
        self.expect([single(self.a, self.b)])
        self.key(window, 'ctrl+shift+Page_Down')
        self.expect([(False, 0, 0, [(1, [self.b, self.a])])])
        self.key(window, 'alt+Up')
        updated = [(False, 0, 0, [(1, [self.b, self.home.as_uri()])])]
        self.expect(updated)
        self.key(window, 'F3')
        self.wait(lambda: len(self.read()[1][0][3]) == 2, 'split')
        self.key(window, 'ctrl+w')
        self.expect(updated)
        self.quit()

    def test_saved_layout(self):
        split = (True, 175, 1, [(1, [self.a, self.b]), (0, [self.c, self.a])])
        self.seed([split, split, single(self.b)])
        self.pref('start-with-dual-pane', 'true')
        self.start(RESTORE, count=3)
        run(NEMO, self.c)
        self.wait(lambda: len(self.read()[1]) == 4, 'fresh serialization')
        self.assertEqual(self.read()[1][:3], [split, split, single(self.b)])
        self.assertEqual(len(self.read()[1][3][3]), 2)
        self.quit()

    def test_invalid_and_unavailable(self):
        for bad in (None, 'truncated', '(1, [])', "(2, [(false, 0, 0, [(0, ['file:///'])])])",
                    "(1, [(false, 0, 0, [(3, ['file:///'])])])",
                    "(1, [(false, 0, 0, [(0, ['file:///'])]), (false, 0, 0, [(0, ['bad'])])])"):
            self.file.unlink(missing_ok=True)
            if bad:
                self.file.write_text(bad)
            self.start(RESTORE)
            self.quit()
            self.expect([single(self.home.as_uri())])
        self.seed([single(self.a, self.b + '/gone', 'dav://127.0.0.1:1/offline/', self.c),
                   single(self.b)])
        self.start(RESTORE, count=2)
        self.expect([single(self.a, self.home.as_uri(), self.home.as_uri(), self.c),
                     single(self.b)])
        self.quit()

    def test_ordinary_startup(self):
        self.seed([single(self.a), single(self.b)])
        self.start()
        self.expect([single(self.home.as_uri())])
        self.quit()
        self.pref('restore-tabs-on-startup', 'true')
        self.start('--tabs', self.b, self.c)
        self.expect([single(self.b, self.c)])
        self.quit()
        self.seed([single(self.a), single(self.a)])
        window, = self.start()
        self.expect([single(self.b, self.c)])
        self.key(window, 'ctrl+w')
        self.expect([single(self.c)])
        self.key(window, 'ctrl+w')
        self.assertEqual(self.browser.wait(timeout=8), 0)
        self.expect([])
        self.seed([single(self.a), single(self.a)])
        self.start(RESTORE, count=2)
        self.assertEqual(run('gsettings', 'get', 'org.nemo.preferences',
                             'restore-tabs-on-startup'), 'true')
        self.quit()

    def test_last_window_fallback(self):
        self.pref('restore-tabs-on-startup', 'true')
        saved = {'saved-split-view': 'true', 'saved-tabs-left': repr([self.a, self.b, self.a]),
                 'saved-tabs-right': repr([self.c, self.b]), 'saved-active-tab-left': '1',
                 'saved-active-tab-right': '1'}
        for key, value in saved.items():
            run('gsettings', 'set', 'org.nemo.window-state', key, value)
        for args in ((), (RESTORE,)):
            # Ordinary launch ignores a valid full session. An explicit
            # request with corrupt data also uses the existing preference.
            self.seed([single(self.c), single(self.c)])
            if args:
                self.file.write_text('truncated')
            self.start(*args)
            self.quit()
            windows = self.read()[1]
            self.assertEqual(len(windows), 1)
            self.assertEqual(windows[0][2:], (0, [(1, [self.a, self.b, self.a]),
                                                 (1, [self.c, self.b])]))

    def test_pending_location(self):
        if not shutil.which('gio') or 'dav' not in Gio.Vfs.get_default().get_supported_uri_schemes():
            self.skipTest('No WebDAV backend')

        # Hold a real first navigation open without external network access.
        blocked, requested, release = threading.Event(), threading.Event(), threading.Event()

        class DAV(BaseHTTPRequestHandler):
            def do_OPTIONS(self):
                self.send_response(200)
                self.send_header('DAV', '1,2')
                self.send_header('Allow', 'OPTIONS, PROPFIND')
                self.end_headers()

            def do_PROPFIND(self):
                if blocked.is_set():
                    requested.set()
                    release.wait(40)
                self.rfile.read(int(self.headers.get('Content-Length', 0)))
                body = (b'<D:multistatus xmlns:D="DAV:"><D:response><D:href>/</D:href>'
                        b'<D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype>'
                        b'</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>'
                        b'</D:response></D:multistatus>')
                self.send_response(207)
                self.send_header('Content-Type', 'application/xml')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        server = ThreadingHTTPServer(('127.0.0.1', 0), DAV)
        self.addCleanup(server.server_close)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)
        remote = f'dav://127.0.0.1:{server.server_port}/'
        run('gio', 'mount', remote)
        self.addCleanup(run, 'gio', 'mount', '-u', remote)
        self.addCleanup(release.set)

        # Do not reopen credentials or tokens, even from an existing file.
        home = self.home.as_uri()
        self.seed([single(self.a, remote + '?token=example', remote + '#example',
                          remote.replace('://', '://user:password@'), remote)])
        self.start(RESTORE)
        self.expect([single(self.a, home, home, home, remote)])
        self.quit()

        self.start(self.a)
        self.expect([single(self.a)])
        blocked.set()
        run(NEMO, remote)
        self.wait(requested.is_set, 'stalled WebDAV request')
        run(NEMO, self.b)
        self.expect([single(self.a), single(self.b)])
        # Pending first navigation must not resurrect intentionally closed windows.
        for window in self.windows(2):
            self.key(window, 'ctrl+w')
        self.expect([])
        self.quit()

        # An explicit restore must retain its input even if another window
        # opens before the delayed tab has committed.
        self.seed([single(self.a, remote), single(self.b)])
        before = self.file.read_bytes()
        for interrupt in (self.quit, lambda: self.stop(self.browser)):
            self.start(RESTORE, count=1)
            run(NEMO, self.c)
            self.windows(2)
            interrupt()
            self.assertEqual(self.file.read_bytes(), before)

        self.start(RESTORE, count=1)
        self.windows(2)
        self.expect([single(self.a, self.home.as_uri()), single(self.b)])
        self.quit()

    def test_session_manager(self):
        # GTK registers with the session manager but exposes no cancel signal.
        manager = 'org.gnome.SessionManager'
        private = manager + '.ClientPrivate'
        path = '/org/gnome/SessionManager'
        client = path + '/Client1'
        xml = f'''<node>
          <interface name="{manager}">
            <method name="RegisterClient">
              <arg type="s" direction="in"/><arg type="s" direction="in"/>
              <arg type="o" direction="out"/>
            </method>
            <method name="UnregisterClient"><arg type="o" direction="in"/></method>
          </interface>
          <interface name="{private}">
            <method name="EndSessionResponse">
              <arg type="b" direction="in"/><arg type="s" direction="in"/>
            </method>
          </interface>
        </node>'''
        clients, replies = [], []

        def handle(bus, sender, obj, interface, method, params, invocation):
            if method == 'RegisterClient':
                clients.append(sender)
                invocation.return_value(GLib.Variant('(o)', (client,)))
            else:
                if method == 'EndSessionResponse':
                    replies.append(params.unpack()[0])
                invocation.return_value(None)

        def signal(name):
            args = None if name == 'CancelEndSession' else GLib.Variant('(u)', (0,))
            self.bus.emit_signal(clients[0], client, private, name, args)
            if args:
                self.wait(lambda: replies, name)
                self.assertTrue(replies.pop())

        for obj, info in zip((path, client), Gio.DBusNodeInfo.new_for_xml(xml).interfaces):
            registration = self.bus.register_object(obj, info, handle)
            self.addCleanup(self.bus.unregister_object, registration)
        name_id = Gio.bus_own_name_on_connection(self.bus, manager, Gio.BusNameOwnerFlags.NONE)
        self.addCleanup(Gio.bus_unown_name, name_id)
        self.wait(lambda: self.owner(manager) == os.getpid(), 'private session manager')
        first, = self.start(self.a)
        run(NEMO, self.b)
        self.expect([single(self.a), single(self.b)])
        self.assertEqual(len(clients), 1)
        signal('QueryEndSession')
        self.key(first, 'ctrl+w')
        remaining, = self.windows(1)
        self.assertEqual(self.read(), (1, [single(self.a), single(self.b)]))
        signal('CancelEndSession')
        self.expect([single(self.b)])
        run(NEMO, self.c)
        before = [single(self.b), single(self.c)]
        self.expect(before)
        self.assertEqual(self.owner('org.Nemo'), self.browser.pid)
        signal('QueryEndSession')
        self.key(remaining, 'ctrl+w')
        self.windows(1)
        signal('EndSession')
        self.assertEqual(self.browser.wait(timeout=8), 0)
        self.assertEqual(self.read(), (1, before))

    def test_private_replacement(self):
        self.seed([single(self.a)])
        self.file.chmod(0o664)
        self.start(RESTORE)
        self.wait(lambda: self.file.stat().st_mode & 0o777 == 0o600, 'private unchanged layout')
        self.file.chmod(0o644)
        run(NEMO, self.b)
        self.expect([single(self.a), single(self.b)])
        self.assertEqual(self.file.stat().st_mode & 0o777, 0o600)

        # A link is replaced without touching its target.
        target = self.home / 'link-target'
        target.write_text('unchanged')
        target.chmod(0o644)
        self.file.unlink()
        self.file.symlink_to(target)
        run(NEMO, self.c)
        self.wait(lambda: not self.file.is_symlink() and self.file.exists(), 'replaced link')
        self.expect([single(self.a), single(self.b), single(self.c)])
        self.assertEqual(self.file.stat().st_mode & 0o777, 0o600)
        self.assertEqual(target.read_text(), 'unchanged')
        self.assertEqual(target.stat().st_mode & 0o777, 0o644)
        self.quit()

    def test_failed_write(self):
        with tempfile.TemporaryFile() as log:
            self.start(self.a, stderr=log)
            self.expect([single(self.a)])
            before = self.file.read_bytes()
            directory = self.file.parent
            mode = directory.stat().st_mode
            try:
                directory.chmod(0o500)
                if os.access(directory, os.W_OK):
                    self.skipTest('Cannot make session directory read-only')
                run(NEMO, self.b)
                self.wait(lambda: b'Could not save browser session' in os.pread(log.fileno(), 65536, 0),
                          'failed write')
                self.assertEqual(self.file.read_bytes(), before)
            finally:
                directory.chmod(mode)
            # Quit retries the exact state which previously failed.
            self.quit()
            self.assertEqual(self.read(), (1, [single(self.a), single(self.b)]))

    def test_running_service(self):
        self.seed([single(self.a), single(self.b)])
        before = self.file.stat().st_mtime_ns
        self.start('--no-default-window', count=0)
        self.wait(lambda: self.owner(FM) == self.browser.pid, 'browser ownership')
        run(NEMO, RESTORE)
        self.windows(2)
        self.quit()
        self.assertEqual(self.file.stat().st_mtime_ns, before)
        window, = self.start(RESTORE, self.c)
        self.expect([single(self.c)])
        run(NEMO, self.a)
        self.expect([single(self.c), single(self.a)])
        self.key(window, 'ctrl+q')
        self.assertEqual(self.browser.wait(timeout=8), 0)
        self.expect([single(self.c), single(self.a)])

    def test_desktop(self):
        apps = self.home / 'data/applications'
        apps.mkdir(parents=True, exist_ok=True)
        (apps / 'private.desktop').write_text(
            f'[Desktop Entry]\nName=Test\nType=Application\nExec="{NEMO}" %U\nMimeType=inode/directory;\n')
        (self.home / 'config/mimeapps.list').write_text(
            '[Default Applications]\ninode/directory=private.desktop;\n')
        self.seed([single(self.a), single(self.a)])
        desktop = subprocess.Popen([DESKTOP])
        self.addCleanup(self.stop, desktop)
        self.wait(lambda: self.owner(FM) == desktop.pid, 'desktop ownership')
        self.start(RESTORE, count=2)
        self.assertEqual(self.owner(FM), desktop.pid)
        self.bus.call_sync(FM, '/org/freedesktop/FileManager1', FM, 'ShowFolders',
                           GLib.Variant('(ass)', ([self.b], '')), None,
                           Gio.DBusCallFlags.NO_AUTO_START, 5000, None)
        self.expect([single(self.a), single(self.a), single(self.b)])
        self.quit()
        self.assertEqual(self.owner(FM), desktop.pid)


if __name__ == '__main__':
    if len(sys.argv) == 3:
        sys.exit(isolated())
    unittest.main(argv=[__file__], verbosity=2)
