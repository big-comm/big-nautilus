shared_module(
  'nautilus-sharing',
  [
    'nautilus-sharing-dialog.c',
    'nautilus-sharing-module.c',
    'nautilus-usershares.c',
  ],
  dependencies: [
    gtk,
    libadwaita,
    nautilus_extension,
  ],
  # The fork's strings live in a domain of their own, so that merging a new
  # Nautilus release cannot overwrite them.
  c_args: [
    '-DG_LOG_DOMAIN="NautilusSharing"',
    '-DGETTEXT_PACKAGE="nautilus-sharing"',
    '-DLOCALEDIR="@0@"'.format(prefix / localedir),
  ],
  install: true,
  install_dir: extensiondir,
)
