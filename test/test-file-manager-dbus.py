#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Black-box FileManager1 regression test with a private bus and X display.

See docs/file-manager-dbus.md for prerequisites and invocation. Only the test
waits for asynchronous state; Nemo itself must update in response to events.
"""

import argparse
import collections
import json
import os
import shlex
import sys
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

from gi.repository import Gio, GLib

NAME = 'org.freedesktop.FileManager1'
PATH = '/org/freedesktop/FileManager1'
PROPERTIES = 'org.freedesktop.DBus.Properties'


class FileManagerDBusTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='nemo-dbus-')
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.env = os.environ.copy()
        self.env.update(HOME=str(self.root),
                        XDG_CONFIG_HOME=str(self.root / 'config'),
                        XDG_CACHE_HOME=str(self.root / 'cache'),
                        XDG_DATA_HOME=str(self.root / 'data'),
                        GSETTINGS_BACKEND='memory', NEMO_PERSIST='1',
                        GDK_BACKEND='x11', NO_AT_BRIDGE='1')
        self.connection = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        # Refuse to touch an existing file manager, even on an accidental run
        # against the user's session. The documented wrapper isolates X too.
        self.assertFalse(self.has_owner(NAME), 'Use a private D-Bus session')
        self.assertFalse(self.has_owner('org.Nemo'), 'Use a private D-Bus session')
        self.assertFalse(self.has_owner('org.NemoDesktop'), 'Use a private D-Bus session')
        self.changes = []
        self.change_errors = []
        subscription = self.connection.signal_subscribe(
            None, PROPERTIES, 'PropertiesChanged', PATH, NAME,
            Gio.DBusSignalFlags.NONE, self.changed)
        self.addCleanup(self.connection.signal_unsubscribe, subscription)
        self.children = []
        self.addCleanup(self.stop_children)
        if OPTIONS.muffin:
            wm = self.start(OPTIONS.muffin, '--x11', '--sm-disable')
            self.wait(lambda: wm.poll() is None and 'window id #' in self.command(
                'xprop', '-root', '_NET_SUPPORTING_WM_CHECK'), 'Muffin startup')
        self.a = self.root / 'one' / 'same name'
        self.b = self.root / 'two' / 'same name'
        self.c = self.root / 'space and ünicode'
        for folder in (self.a, self.b, self.c):
            folder.mkdir(parents=True)

    def stop_children(self):
        errors = []
        for process, log in reversed(self.children):
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            log.seek(0)
            output = log.read()
            log.close()
            if output:
                print(output, flush=True)
            for domain in ('Nemo-CRITICAL', 'GLib-CRITICAL', 'GLib-GIO-CRITICAL', 'GLib-GObject-CRITICAL'):
                if domain in output:
                    errors.append(output)
        self.assertEqual(errors, [])

    def settle_changes(self):
        # Drain notifications already sent before the next no-change assertion.
        deadline = time.monotonic() + 0.2
        while time.monotonic() < deadline:
            while GLib.MainContext.default().pending():
                GLib.MainContext.default().iteration(False)
            time.sleep(0.01)

    def start(self, executable, *arguments):
        log = tempfile.TemporaryFile(mode='w+')
        process = subprocess.Popen([executable, *arguments], env=self.env,
                                   stdout=log, stderr=log)
        self.children.append((process, log))
        return process

    def desktop_ready(self, process):
        self.assertIsNone(process.poll(), 'Desktop process exited')
        result = subprocess.run(['xdotool', 'search', '--onlyvisible', '--pid',
                                 str(process.pid)], text=True, capture_output=True,
                                timeout=10)
        return any('_NET_WM_WINDOW_TYPE_DESKTOP' in self.command(
            'xprop', '-id', xid, '_NET_WM_WINDOW_TYPE')
                   for xid in result.stdout.splitlines())

    def call(self, destination, path, interface, method, parameters=None):
        return self.connection.call_sync(
            destination, path, interface, method, parameters, None,
            Gio.DBusCallFlags.NO_AUTO_START, 2000, None).unpack()

    def has_owner(self, name):
        return self.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
                         'org.freedesktop.DBus', 'NameHasOwner',
                         GLib.Variant('(s)', (name,)))[0]

    def owner_pid(self):
        return self.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
                         'org.freedesktop.DBus', 'GetConnectionUnixProcessID',
                         GLib.Variant('(s)', (NAME,)))[0]

    def changed(self, connection, sender, path, interface, signal, parameters):
        iface, changed, invalidated = parameters.unpack()
        if (parameters.get_type_string() != '(sa{sv}as)'
                or iface != NAME or invalidated):
            self.change_errors.append(parameters.print_(True))
        self.changes.append(changed)

    def wait(self, predicate, description, timeout=40):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            while GLib.MainContext.default().pending():
                GLib.MainContext.default().iteration(False)
            if predicate():
                return
            time.sleep(0.05)
        self.fail('Timed out: ' + description)

    def snapshot(self):
        return self.call(NAME, PATH, PROPERTIES, 'GetAll',
                         GLib.Variant('(s)', (NAME,)))[0]

    def expect(self, windows, description):
        def matches():
            current = self.snapshot()
            mapped = current['OpenWindowsWithLocations']
            return (set(mapped) == set(windows)
                    and all(collections.Counter(mapped[key])
                            == collections.Counter(uris)
                            for key, uris in windows.items())
                    and set(current['OpenLocations'])
                    == {uri for uris in windows.values() for uri in uris}
                    and len(current['OpenLocations'])
                    == len(set(current['OpenLocations'])))
        try:
            self.wait(matches, description)
        except AssertionError as error:
            self.fail(str(error) + '; actual: ' + repr(self.snapshot()))
        # Allow GTK layout and focus changes to settle before the next key.
        time.sleep(0.15)
        print('PASS:', description, self.snapshot(), flush=True)

    def open_window(self, uri):
        previous = set(self.snapshot()['OpenWindowsWithLocations'])
        self.call(NAME, PATH, NAME, 'ShowFolders',
                  GLib.Variant('(ass)', ([uri], '')))
        self.wait(lambda: len(set(self.snapshot()['OpenWindowsWithLocations'])
                              - previous) == 1, 'new window')
        key = (set(self.snapshot()['OpenWindowsWithLocations']) - previous).pop()
        self.wait(lambda: self.snapshot()['OpenWindowsWithLocations'][key] == [uri],
                  'new window location')
        return key

    def command(self, *arguments):
        return subprocess.check_output(arguments, text=True, timeout=10).strip()

    def xid(self, key):
        ids = self.command('xdotool', 'search', '--onlyvisible', '--pid',
                           str(self.browser.pid)).splitlines()
        for xid in ids:
            value = self.command('xprop', '-id', xid, '_GTK_WINDOW_OBJECT_PATH')
            if '"' + key + '"' in value:
                owner = self.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
                                  'org.freedesktop.DBus', 'GetNameOwner',
                                  GLib.Variant('(s)', (NAME,)))[0]
                self.assertIn('"' + owner + '"', self.command(
                    'xprop', '-id', xid, '_GTK_UNIQUE_BUS_NAME'))
                return xid
        self.fail('No native window with GTK path ' + key)

    def key(self, window, key):
        self.command('xdotool', 'windowfocus', '--sync', self.xid(window))
        time.sleep(0.05)
        self.command('xdotool', 'key', '--clearmodifiers', key)
        time.sleep(0.15)

    def navigate(self, window, uri):
        self.key(window, 'ctrl+l')
        self.command('xdotool', 'type', '--clearmodifiers', '--delay', '5', uri)
        self.command('xdotool', 'key', '--clearmodifiers', 'Return')

    def check_tools(self):
        snapshot = self.snapshot()
        for prop, signature in (('OpenLocations', 'as'),
                                ('OpenWindowsWithLocations', 'a{sas}')):
            text = self.command('gdbus', 'call', '--session', '--dest', NAME,
                                '--object-path', PATH, '--method',
                                PROPERTIES + '.Get', NAME, prop)
            self.assertEqual(GLib.Variant.parse(None, text, None, None).unpack()[0],
                             snapshot[prop])
            text = self.command('busctl', '--user', '--json=short', 'get-property',
                                NAME, PATH, NAME, prop)
            result = json.loads(text)
            self.assertEqual(result['type'], signature)
            self.assertEqual(result['data'], snapshot[prop])
            print('PASS: gdbus and busctl', prop, text, flush=True)

    def test_locations(self):
        # Early exit must also be safe before the asynchronous bus export.
        quick_exit = self.start(OPTIONS.nemo, '--quit')
        self.wait(lambda: quick_exit.poll() is not None, 'quit without browser windows')
        self.assertEqual(quick_exit.returncode, 0)
        self.wait(lambda: not self.has_owner(NAME), 'service released after quit')

        # Desktop-first startup used to leave the desktop owning empty properties.
        desktop = self.start(OPTIONS.desktop)
        self.wait(lambda: self.desktop_ready(desktop), 'desktop window startup')
        self.assertFalse(self.has_owner(NAME))
        self.browser = self.start(OPTIONS.nemo, '--no-default-window')
        self.wait(lambda: self.has_owner(NAME), 'browser service startup')
        self.assertEqual(self.owner_pid(), self.browser.pid)
        self.expect({}, 'no browser windows, desktop enabled')
        self.check_tools()

        a, b, c = self.a.as_uri(), self.b.as_uri(), self.c.as_uri()
        first = self.open_window(a)
        second = self.open_window(b)
        self.expect({first: [a], second: [b]}, 'multiple windows, identical directory names')
        self.check_tools()
        self.settle_changes()
        self.changes.clear()
        self.key(first, 'ctrl+r')
        self.expect({first: [a], second: [b]}, 'focus and reload preserve both properties')
        self.settle_changes()
        self.assertEqual(self.changes, [])
        self.changes.clear()
        self.key(first, 'ctrl+t')
        self.expect({first: [a, a], second: [b]}, 'duplicate tabs')
        self.settle_changes()
        self.assertFalse(any('OpenLocations' in change for change in self.changes),
                         'A duplicate tab must only change the window mapping')
        self.navigate(first, c)
        self.expect({first: [a, c], second: [b]}, 'inactive tab and directory navigation')
        expected = self.snapshot()
        self.wait(lambda: any(change.get('OpenLocations') == expected['OpenLocations']
                  and change.get('OpenWindowsWithLocations')
                  == expected['OpenWindowsWithLocations'] for change in self.changes),
                  'both properties in one navigation notification')
        self.changes.clear()
        self.key(first, 'ctrl+r')
        self.expect({first: [a, c], second: [b]}, 'reload keeps location properties unchanged')
        time.sleep(0.3)
        while GLib.MainContext.default().pending():
            GLib.MainContext.default().iteration(False)
        self.assertEqual(self.changes, [], 'Reload must not emit unchanged properties')
        self.key(first, 'F3')
        self.expect({first: [a, c, c], second: [b]}, 'split-view pane')
        # F6 switches the active split pane without using a window title.
        self.key(first, 'F6')
        self.navigate(first, b)
        self.expect({first: [a, c, b], second: [b]}, 'both split panes, global deduplication')
        self.check_tools()

        self.key(first, 'ctrl+w')
        self.expect({first: [a, c], second: [b]}, 'closing a tab in a split pane')
        self.key(first, 'ctrl+w')
        self.expect({first: [c], second: [b]}, 'closing the last tab in a split pane')
        # Rename through Nemo so its file model follows the new location.
        self.navigate(second, self.root.as_uri())
        self.expect({first: [c], second: [self.root.as_uri()]}, 'parent directory open')
        time.sleep(0.5)
        renamed = self.c.with_name('renamed folder')
        self.call(NAME, PATH, NAME, 'ShowItems',
                  GLib.Variant('(ass)', ([c], '')))
        time.sleep(0.3)
        self.key(second, 'F2')
        self.command('xdotool', 'key', '--clearmodifiers', 'ctrl+a')
        self.command('xdotool', 'type', '--clearmodifiers', '--delay', '5', renamed.name)
        self.command('xdotool', 'key', '--clearmodifiers', 'Return')
        self.wait(renamed.exists, 'rename operation')
        a = renamed.as_uri()
        self.expect({first: [a], second: [self.root.as_uri()]}, 'renaming an open directory')
        self.navigate(second, b)
        self.expect({first: [a], second: [b]}, 'navigation after rename')

        self.navigate(first, 'trash:///')
        self.expect({first: ['trash:///'], second: [b]}, 'special URI scheme')
        self.check_tools()
        if OPTIONS.remote_uri:
            self.navigate(first, OPTIONS.remote_uri)
            self.expect({first: [OPTIONS.remote_uri], second: [b]}, 'remote filesystem location')
            self.check_tools()
        if OPTIONS.volume_uri:
            self.navigate(first, OPTIONS.volume_uri)
            self.expect({first: [OPTIONS.volume_uri], second: [b]}, 'mounted volume location')

        # Check the actual values in the notifications, not just eventual GetAll.
        self.wait(lambda: any('OpenLocations' in change for change in self.changes)
                  and any('OpenWindowsWithLocations' in change for change in self.changes),
                  'property-change notifications')
        for prop in ('OpenLocations', 'OpenWindowsWithLocations'):
            self.assertTrue(any(c.get(prop) == self.snapshot()[prop] for c in self.changes))
        self.assertEqual(self.change_errors, [])
        print('PASS: PropertiesChanged values and signatures', flush=True)

        self.key(first, 'ctrl+w')
        self.expect({second: [b]}, 'closing a window')
        self.key(second, 'ctrl+w')
        self.expect({}, 'closing the last window')
        self.check_tools()
        desktop.terminate()
        desktop.wait(timeout=5)
        self.expect({}, 'desktop disabled')
        self.assertEqual(self.owner_pid(), self.browser.pid)
        third = self.open_window(a)
        self.expect({third: [a]}, 'browser with desktop disabled')
        desktop = self.start(OPTIONS.desktop)
        self.wait(lambda: self.desktop_ready(desktop), 'desktop window restarted')
        self.assertEqual(self.owner_pid(), self.browser.pid)
        self.expect({third: [a]}, 'browser-first desktop startup preserves ownership')
        self.key(third, 'ctrl+w')
        self.expect({}, 'empty state after desktop restart')

    def quit_browser(self):
        if self.has_owner('org.Nemo'):
            self.call('org.Nemo', '/org/Nemo', 'org.gtk.Actions', 'Activate',
                      GLib.Variant('(sava{sv})', ('quit', [], {})))
            self.wait(lambda: not self.has_owner('org.Nemo'), 'browser shutdown')

    def browser_exported(self):
        try:
            self.call('org.Nemo', PATH, PROPERTIES, 'GetAll',
                      GLib.Variant('(s)', (NAME,)))
        except GLib.Error as error:
            if Gio.dbus_error_get_remote_error(error) in (
                    'org.freedesktop.DBus.Error.UnknownMethod',
                    'org.freedesktop.DBus.Error.UnknownObject'):
                return False
            raise
        return True

    def test_activation_and_ownership(self):
        # The private bus's service file must activate this build, not an
        # installed Nemo. The desktop must never prevent that activation.
        desktop = self.start(OPTIONS.desktop)
        self.wait(lambda: self.desktop_ready(desktop), 'desktop before activation')
        self.assertFalse(self.has_owner(NAME))
        self.addCleanup(self.quit_browser)
        activation_env = {key: self.env[key] for key in (
            'HOME', 'XDG_CONFIG_HOME', 'XDG_CACHE_HOME', 'XDG_DATA_HOME',
            'GSETTINGS_BACKEND', 'GDK_BACKEND', 'NO_AT_BRIDGE', 'NEMO_PERSIST')}
        self.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
                  'org.freedesktop.DBus', 'UpdateActivationEnvironment',
                  GLib.Variant('(a{ss})', (activation_env,)))
        result = self.connection.call_sync(
            NAME, PATH, PROPERTIES, 'GetAll', GLib.Variant('(s)', (NAME,)),
            None, Gio.DBusCallFlags.NONE, 40000, None).unpack()[0]
        pid = self.owner_pid()
        self.assertEqual(Path('/proc/{}/exe'.format(pid)).resolve(), Path(OPTIONS.nemo))
        self.assertEqual(result, {'OpenLocations': [], 'OpenWindowsWithLocations': {}})
        print('PASS: desktop-only D-Bus activation starts the tested browser', flush=True)
        self.call(NAME, PATH, NAME, 'ShowFolders',
                  GLib.Variant('(ass)', ([self.a.as_uri()], '')))
        self.wait(lambda: self.snapshot()['OpenLocations'] == [self.a.as_uri()],
                  'activated ShowFolders')
        self.check_tools()
        # Quit with windows present, exercising cancellation of lifecycle work.
        self.quit_browser()
        self.wait(lambda: not self.has_owner(NAME), 'activation service released')

        # Another file manager's ownership must be respected. Nemo can queue
        # for the name and publish its current state once that owner releases it.
        reply = self.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
                          'org.freedesktop.DBus', 'RequestName',
                          GLib.Variant('(su)', (NAME, 4)))[0]
        self.assertEqual(reply, 1)
        self.addCleanup(self.call, 'org.freedesktop.DBus', '/org/freedesktop/DBus',
                        'org.freedesktop.DBus', 'ReleaseName', GLib.Variant('(s)', (NAME,)))
        self.browser = self.start(OPTIONS.nemo, '--no-default-window')
        self.wait(lambda: self.has_owner('org.Nemo'), 'browser behind existing owner')
        self.assertEqual(self.owner_pid(), os.getpid())
        self.wait(self.browser_exported, 'browser interface exported behind existing owner')
        self.call('org.Nemo', PATH, NAME, 'ShowFolders',
                  GLib.Variant('(ass)', ([self.b.as_uri()], '')))
        self.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
                  'org.freedesktop.DBus', 'ReleaseName', GLib.Variant('(s)', (NAME,)))
        self.wait(lambda: self.has_owner(NAME) and self.owner_pid() == self.browser.pid,
                  'queued browser ownership')
        self.wait(lambda: self.snapshot()['OpenLocations'] == [self.b.as_uri()],
                  'current state after name acquisition')
        self.check_tools()
        self.quit_browser()
        self.wait(lambda: not self.has_owner(NAME), 'queued service released')
        self.assertIsNone(desktop.poll())
        print('PASS: existing owner respected, queued acquisition, shutdown', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('nemo', type=lambda p: str(Path(p).resolve()))
    parser.add_argument('desktop', type=lambda p: str(Path(p).resolve()))
    parser.add_argument('--muffin', type=lambda p: str(Path(p).resolve()),
                        help='Run a private Muffin with isolated settings')
    parser.add_argument('--session', action='store_true', help=argparse.SUPPRESS)
    parser.add_argument('--remote-uri', help='URI of an accessible test remote directory')
    parser.add_argument('--volume-uri', help='URI of a directory on a mounted test volume')
    OPTIONS = parser.parse_args()
    if not OPTIONS.session:
        # Isolate the bus, display, service activation and every process's
        # settings, including Muffin's global keyboard shortcuts.
        with tempfile.TemporaryDirectory(prefix='nemo-dbus-session-') as session:
            session_root = Path(session)
            services = session_root / 'data' / 'dbus-1' / 'services'
            services.mkdir(parents=True)
            template = Path(__file__).resolve().parent.parent / 'data' / 'nemo.FileManager1.service.in'
            service = template.read_text().replace('@bindir@/nemo', shlex.quote(OPTIONS.nemo))
            (services / (NAME + '.service')).write_text(service)
            runtime = session_root / 'runtime'
            runtime.mkdir(mode=0o700)
            env = os.environ.copy()
            env.update(HOME=session, XDG_CONFIG_HOME=session + '/config',
                       XDG_CACHE_HOME=session + '/cache', XDG_DATA_HOME=session + '/data',
                       XDG_RUNTIME_DIR=str(runtime), GSETTINGS_BACKEND='memory',
                       NO_AT_BRIDGE='1', GDK_BACKEND='x11', NEMO_PERSIST='1')
            result = subprocess.run(['dbus-run-session', '--', 'xvfb-run', '-a',
                                     sys.executable, str(Path(__file__).resolve()),
                                     '--session', *sys.argv[1:]], env=env)
            sys.exit(result.returncode)
    unittest.main(argv=[__file__], verbosity=2)
