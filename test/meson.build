
test('Search Engine test',
  executable('test-nemo-search-engine',
    [ 'test-nemo-search-engine.c' ],
    include_directories: [ rootInclude, ],
    dependencies: [ gtk, nemo_private ],
  ),
  args: []
)

test('Directory Async test',
  executable('test-nemo-directory-async',
    [ 'test-nemo-directory-async.c' ],
    include_directories: [ rootInclude, ],
    dependencies: [ gtk, nemo_private ],
  ),
  args: []
)

test('Copy test',
  executable('test-nemo-copy',
    [ 'test-copy.c', 'test.c' ],
    include_directories: [ rootInclude, ],
    dependencies: [ gtk, nemo_private ],
    c_args: nemo_definitions,
  ),
  args: []
)

test('Content Search test',
  executable('test-nemo-search-content',
    [ 'test-nemo-search-content.c' ],
    include_directories: [ rootInclude, ],
    dependencies: [ gtk, nemo_private ],
  ),
  args: []
)

if get_option('session_tests')
  python = find_program('python3')
  foreach tool : ['xdotool', 'xvfb-run', 'dbus-run-session', 'glib-compile-schemas']
    find_program(tool)
  endforeach
  run_command(python, '-c', 'from gi.repository import Gio, GLib', check: true)
  test('Browser session', python,
    args: [files('test-restore-session.py'), nemo, nemoDesktop],
    suite: 'session',
    timeout: 120,
  )
endif
