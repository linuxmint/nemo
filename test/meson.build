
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

if get_option('dbus_tests')
  find_program('dbus-run-session')
  find_program('xvfb-run')
  python = find_program('python3')
  foreach tool : ['xdotool', 'xprop', 'gdbus', 'busctl']
    find_program(tool)
  endforeach
  run_command(python, '-c', 'from gi.repository import Gio, GLib', check: true)

  test_schema = import('fs').copyfile(
    '../libnemo-private/org.nemo.gschema.xml', 'org.nemo.gschema.xml')
  test_schema_cache = custom_target('file-manager-test-schemas',
    input: test_schema,
    output: 'gschemas.compiled',
    command: [find_program('glib-compile-schemas'), meson.current_build_dir()],
  )

  dbus_test_args = [files('test-file-manager-dbus.py'), nemo, nemoDesktop]
  dbus_test_env = ['GSETTINGS_SCHEMA_DIR=' + meson.current_build_dir()]
  test('FileManager1 locations', python,
    args: dbus_test_args,
    env: dbus_test_env,
    depends: test_schema_cache,
    suite: 'dbus',
    timeout: 240,
    is_parallel: false,
  )

  muffin = find_program('muffin', required: false)
  if muffin.found()
    test('FileManager1 locations with Muffin', python,
      args: dbus_test_args + ['--muffin', muffin.full_path()],
      env: dbus_test_env,
      depends: test_schema_cache,
      suite: 'dbus',
      timeout: 240,
      is_parallel: false,
    )
  endif
endif
