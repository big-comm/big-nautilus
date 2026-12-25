tests = {
  'test-bookmarks': {},
  'test-directory': {},
  'test-file': {},
  'test-file-metadata': {},
  'test-file-operations-archive': {},
  'test-file-operations-copy-files': {},
  'test-file-operations-link': {},
  'test-file-operations-move-files': {},
  'test-file-operations-rename': {},
  'test-file-operations-trash-or-delete': {},
  'test-file-utilities': {},
  'test-filename-common-prefix': {},
  'test-filename-utilities': {},
  'test-nautilus-search-engine': {},
  'test-nautilus-search-engine-model': {},
  'test-nautilus-search-engine-simple': {},
  'test-ui-utilities': {},
  'test-search-engine-bigsearch': {},
  'test-tag-colors': {},
  'test-tag-directory': {},
  'test-terminal-utils': {},
  'test-usershares': {},
}

foreach test_name, extra_args : tests
  source = test_name + '.c'
  suite = ['displayless'] + extra_args.get('suite', [])
  test_exe = executable(test_name, source, dependencies: [libnautilus_dep, libtestutils_dep])
  is_parallel = extra_args.get('is_parallel', true)

  test(
    test_name,
    test_exe,
    env: [
      test_env,
      'G_TEST_BUILDDIR=@0@'.format(meson.current_build_dir()),
      'G_TEST_SRCDIR=@0@'.format(meson.current_source_dir())
    ],
    is_parallel: is_parallel,
    timeout: 480,
    suite: suite,
  )
endforeach
