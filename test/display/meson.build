tests = {
  'test-nautilus-directory-async': {},
  'test-file-operations-create': {},
  'test-files-view': {
    'suite': ['tracker'],
    'tracker': true,
    'is_parallel' : false,
  },
  'test-icon-info': {},
  'test-image': {},
  'test-sidebar': {
    'is_parallel' : false,
  },
  'test-portal-file-chooser': {
    'is_parallel' : false,
  },
  'test-thumbnails': {},
  'test-terminal-widget': {
    'is_parallel' : false,
  },
  'test-view-model': {},
  'test-program-choosing': {},
  'test-window-journey': {
    'is_parallel' : false,
  },
}

foreach test_name, extra_args : tests
  source = test_name + '.c'
  suite = ['display'] + extra_args.get('suite', [])
  test_exe = executable(test_name, source, dependencies: [libnautilus_dep, libtestutils_dep])
  args = []
  exe = []
  is_parallel = extra_args.get('is_parallel', true)

  if extra_args.get('tracker', false)
    # Tests that read and write from the Tracker index are run using 'tracker-sandbox'
    # script to use a temporary instance of tracker-miner-fs instead of the session one.
    exe = tracker_sandbox
    args = ['test-sandbox', '--store-tmpdir', '--index-recursive-tmpdir', test_exe]
  else
    exe = test_exe
  endif

  test(
    test_name,
    exe,
    args: args,
    env: [
      test_env,
      # These tests make warnings fatal, and GTK warns about the Compose file
      # of some locales (pt_BR.UTF-8) as soon as a text input is created. It
      # picks that file by LC_CTYPE, then by LANG, whatever LC_ALL says.
      'LC_ALL=C.UTF-8',
      'LC_CTYPE=C.UTF-8',
      'LANG=C.UTF-8',
      'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
      'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir())
    ],
    is_parallel: is_parallel,
    timeout: 480,
    suite: suite,
  )
endforeach

# A measuring tool, not a test: see the top of the file.
executable('search-probe', 'search-probe.c', dependencies: [libnautilus_dep, libtestutils_dep])
