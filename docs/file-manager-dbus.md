# FileManager1 location properties

The browser process (`nemo`) owns `org.freedesktop.FileManager1` on the session
bus and exports `/org/freedesktop/FileManager1`. `nemo-desktop` does not claim
this name. D-Bus activation starts the browser, including when desktop icon
management is disabled. Other file managers still follow normal D-Bus name
ownership rules; Nemo does not replace an existing owner.

The read-only properties on `org.freedesktop.FileManager1` are:

* `OpenLocations` (`as`): unique, complete location URIs across browser windows,
  including inactive tabs and both split-view panes.
* `OpenWindowsWithLocations` (`a{sas}`): each GTK application window object path
  mapped to all its tab location URIs, across both panes. Repeated URIs within
  a window are retained. This is compatible with the
  [Nautilus extension](https://gitlab.gnome.org/GNOME/nautilus/-/blob/gnome-46/data/freedesktop-dbus-interfaces.xml)
  and its [window mapping](https://gitlab.gnome.org/GNOME/nautilus/-/blob/gnome-46/src/nautilus-application.c).

Locations come from each slot's committed `GFile`, using `g_file_get_uri()`.
There is no local-path filter: remote filesystems, mounted volumes, `trash:`,
`network:`, `recent:` and Nemo search URIs are included when open. A pending or
failed navigation does not replace the last committed location. A new slot
without a committed location contributes no URI. Desktop and auxiliary dialog
windows are excluded. With no browser windows the values are `[]` and `{}`.

Updates follow window and slot addition/removal, tab transfers, navigation and
renames of open directories. An idle callback coalesces events after the slot
and pane lists have been updated; there is no periodic scan. Both properties
are set from one snapshot. The generated GDBus skeleton emits
`org.freedesktop.DBus.Properties.PropertiesChanged` with changed values, without
invalidating them, and suppresses unchanged values. Window IDs and URI arrays
are sorted for comparison, so focus changes and duplicate locations do not
produce unnecessary global notifications. Pending collection work is cancelled
on shutdown and disposal. Consumers should treat the arrays as unordered and
track the service owner as well as property changes.
The mapping does not encode the active tab, pane boundaries or geometry.

## Correlating a native window

For example, a key can be `/org/Nemo/window/1`. This uses
`gtk_application_window_get_id()` and the application's D-Bus object path,
as in Nautilus. It is neither an X11 XID nor a Muffin stable sequence number,
and is only valid for the lifetime of that application window.

On X11, GTK publishes `_GTK_WINDOW_OBJECT_PATH` and `_GTK_UNIQUE_BUS_NAME` on
the native client window. Match the former to a mapping key and the latter to
the unique owner returned by `org.freedesktop.DBus.GetNameOwner` for
`org.freedesktop.FileManager1`. Match both, since paths can repeat after a
process restart. No title matching is necessary:

```sh
xprop -id "$xid" _GTK_WINDOW_OBJECT_PATH _GTK_UNIQUE_BUS_NAME
gdbus call --session --dest org.freedesktop.DBus \
  --object-path /org/freedesktop/DBus \
  --method org.freedesktop.DBus.GetNameOwner org.freedesktop.FileManager1
```

[Muffin's MetaWindow API](https://github.com/linuxmint/muffin/blob/master/src/meta/window.h)
exposes `get_gtk_window_object_path()` and `get_gtk_unique_bus_name()` to
Cinnamon extensions, along with `get_xwindow()` on X11. The GTK identifiers
provide the join; exporting an additional XID property is unnecessary. GTK's
window path also avoids imposing an X11 identifier on Wayland clients, where
compositor-side metadata availability depends on the backend and compositor.

## Inspecting properties and notifications

```sh
gdbus call --session --dest org.freedesktop.FileManager1 \
  --object-path /org/freedesktop/FileManager1 \
  --method org.freedesktop.DBus.Properties.GetAll org.freedesktop.FileManager1
busctl --user get-property org.freedesktop.FileManager1 \
  /org/freedesktop/FileManager1 org.freedesktop.FileManager1 OpenLocations
busctl --user get-property org.freedesktop.FileManager1 \
  /org/freedesktop/FileManager1 org.freedesktop.FileManager1 OpenWindowsWithLocations
gdbus monitor --session --dest org.freedesktop.FileManager1 \
  --object-path /org/freedesktop/FileManager1
busctl --user monitor org.freedesktop.FileManager1
```

## Regression test

Build Nemo normally with Meson and Ninja. The black-box regression test needs
Python 3 with PyGObject/Gio, `dbus-run-session`, Xvfb/`xvfb-run`, `xdotool`,
`xprop`, `gdbus` and `busctl`. These are test tools, not new Nemo dependencies.
It creates a private bus and Xvfb display, temporary user and runtime directories,
a private activation service pointing to the tested binary, and in-memory
settings for every process. No installed service or active desktop is used.
Enable it with `meson configure build -Ddbus_tests=true`, then run
`meson test -C build --suite dbus`. If `muffin` is available, Meson also runs
the complete suite with an isolated X11 Muffin instance.

For a direct invocation:

```sh
mkdir -p build/test-schemas
cp libnemo-private/org.nemo.gschema.xml build/test-schemas/
glib-compile-schemas build/test-schemas
GSETTINGS_SCHEMA_DIR="$PWD/build/test-schemas" \
  python3 test/test-file-manager-dbus.py build/src/nemo build/src/nemo-desktop
# Add --muffin /usr/bin/muffin to test with the window manager.
```

Always isolate the window manager's settings too: a configured global Ctrl+W
binding can consume the key before Nemo receives it. The test starts Muffin
with the same temporary directories and `GSETTINGS_BACKEND=memory` as Nemo;
it never modifies the active session's shortcuts.

The tests cover early shutdown, empty state, multiple windows with identical
directory names, inactive and duplicate tabs, split panes, navigation, directory
renames, closure, both desktop/browser startup orders, GTK native-window
metadata, property notifications, and both command-line D-Bus clients. They
also check activation while only the desktop is running, confirm the activated
executable, respect an existing service owner, test queued ownership with
already-open locations, and check shutdown. No-op focus/reload and duplicate-tab
checks ensure unchanged global locations do not generate notifications.

To exercise a live remote filesystem and a mounted volume, provide accessible
test directories with the appropriate GVfs backends installed:

```sh
# Add these arguments to the direct invocation above:
# --remote-uri 'dav://127.0.0.1:8080/'
# --volume-uri 'file:///media/test-volume'
```

Use a disposable remote share and volume. Navigate to another remote folder,
close its tab and unmount the volume to check the existing navigation/unmount
paths. Also drag a tab between windows and between split panes while monitoring
the properties: its URI must leave the source window and enter the destination,
without losing other inactive tabs. These drag-and-drop and hotplug checks
require additional manual verification. Native Wayland and physical removable
devices are not covered by this X11 suite; no compatibility claim for either
follows from a passing test. A full Cinnamon session is separate from the
standalone Muffin test.
