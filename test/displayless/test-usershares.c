#include <config.h>

#include <locale.h>

/* Stand-ins for net and for the share directory it keeps, made by the test
 * that needs them. */
static char *fake_net;
#define NET_COMMAND fake_net
static char *fake_usershare_dir;
#define USERSHARE_DIR fake_usershare_dir

/* The share file reader and parser are private to the extension. */
#include "../../extensions/sharing/nautilus-usershares.c"

/* A share file as net 4.25 wrote it, while smbd was stopped. */
static const char *written_by_net =
    "#VERSION 2\n"
    "path=/srv/share-test\n"
    "comment=\n"
    "usershare_acl=S-1-1-0:R,S-1-22-1-1000:F\n"
    "guest_ok=y\n"
    "sharename=Share Test\n";

static void
test_share_read_back (void)
{
    g_autoptr (NautilusUsershare) share = parse_share (written_by_net);

    g_assert_nonnull (share);
    g_assert_cmpstr (share->name, ==, "Share Test");
    g_assert_cmpstr (share->path, ==, "/srv/share-test");
    g_assert_cmpstr (share->comment, ==, "");
    g_assert_false (share->writable);
    g_assert_true (share->guests);
}

/* Full control for the owner alone does not make the share writable for
 * everyone; full control for everyone does, in either case. */
static void
test_writable_only_for_everyone (void)
{
    g_assert_false (acl_lets_everyone_write ("S-1-1-0:R,S-1-22-1-1000:F"));
    g_assert_true (acl_lets_everyone_write ("S-1-1-0:F,S-1-22-1-1000:F"));
    g_assert_true (acl_lets_everyone_write ("S-1-22-1-1000:R,s-1-1-0:f,"));
    g_assert_false (acl_lets_everyone_write ("S-1-1-0:D"));
    g_assert_false (acl_lets_everyone_write (""));
}

static void
test_incomplete_share_refused (void)
{
    g_autoptr (NautilusUsershare) no_name = parse_share ("#VERSION 2\npath=/srv/a\n");
    g_autoptr (NautilusUsershare) no_path = parse_share ("#VERSION 2\nsharename=a\n");
    g_autoptr (NautilusUsershare) bad_name = parse_share ("path=/srv/a\nsharename=a\xff\n");
    g_autoptr (NautilusUsershare) bad_comment = parse_share ("path=/srv/a\nsharename=a\ncomment=\xfe\n");
    g_autoptr (NautilusUsershare) prefix_key = parse_share ("pathname=/srv/a\nsharename=a\n");
    g_autoptr (NautilusUsershare) empty_path = parse_share ("path=\nsharename=a\n");
    g_autoptr (NautilusUsershare) empty_name = parse_share ("path=/srv/a\nsharename=\n");

    g_assert_null (no_name);
    g_assert_null (no_path);
    g_assert_null (bad_name);
    g_assert_null (prefix_key);
    g_assert_null (empty_path);
    g_assert_null (empty_name);
    g_assert_nonnull (bad_comment);
    g_assert_cmpstr (bad_comment->comment, ==, "");
}

/* Any member of the sambashare group writes to the share directory: a link,
 * a FIFO or a file over Samba's limit is not read, and the FIFO does not hold
 * the reading thread. */
static void
test_hostile_share_files_refused (void)
{
    g_autoptr (GError) error = NULL;
    g_autofree char *dir = g_dir_make_tmp ("usershares-XXXXXX", &error);
    g_autofree char *regular = NULL;
    g_autofree char *large = NULL;
    g_autofree char *fifo = NULL;
    g_autofree char *link = NULL;
    g_autofree char *oversized = g_strnfill (USERSHARE_FILE_MAX + 1, 'a');
    g_autofree char *contents = NULL;
    uid_t owner = (uid_t) -1;

    g_assert_no_error (error);
    regular = g_build_filename (dir, "share-test", NULL);
    large = g_build_filename (dir, "large", NULL);
    fifo = g_build_filename (dir, "fifo", NULL);
    link = g_build_filename (dir, "link", NULL);
    g_assert_true (g_file_set_contents (regular, written_by_net, -1, NULL));
    g_assert_true (g_file_set_contents (large, oversized, -1, NULL));
    g_assert_cmpint (mkfifo (fifo, 0600), ==, 0);
    g_assert_cmpint (symlink (regular, link), ==, 0);

    contents = read_share_file (dir, "share-test", &owner);
    g_assert_cmpstr (contents, ==, written_by_net);
    g_assert_cmpuint (owner, ==, getuid ());
    g_assert_null (read_share_file (dir, "large", &owner));
    g_assert_null (read_share_file (dir, "fifo", &owner));
    g_assert_null (read_share_file (dir, "link", &owner));
    g_assert_null (read_share_file (dir, "missing", &owner));

    for (const char *const *file = (const char *const[]) { regular, large, fifo, link, NULL };
         *file != NULL; file++)
    {
        g_assert_cmpint (g_unlink (*file), ==, 0);
    }
    g_assert_cmpint (g_rmdir (dir), ==, 0);
}

/* A directory of the test's own with a net that keeps its shares in
 * "shares", records its calls in "calls" and refuses to delete "Old".
 * @share_file is the shell word for the file a share goes in: "$4", its
 * name, or one fixed file for names Samba lowers alike. */
static char *
start_fake_samba (const char *share_file)
{
    g_autoptr (GError) error = NULL;
    char *dir = g_dir_make_tmp ("usershares-XXXXXX", &error);
    g_autofree char *script = NULL;

    g_assert_no_error (error);
    fake_net = g_build_filename (dir, "net", NULL);
    fake_usershare_dir = g_build_filename (dir, "shares", NULL);
    g_assert_cmpint (g_mkdir (fake_usershare_dir, 0700), ==, 0);
    script = g_strdup_printf ("#!/bin/sh\n"
                              "echo \"$2 $4\" >> \"${0%%/*}/calls\"\n"
                              "file=\"${0%%/*}/shares/\"%s\n"
                              "case \"$2 $4\" in\n"
                              "'delete Old')\n"
                              "    echo 'net usershare delete: refused' >&2\n"
                              "    exit 255\n"
                              "    ;;\n"
                              "delete*) rm \"$file\" ;;\n"
                              "add*) printf 'path=%%s\\nsharename=%%s\\n' \"$5\" \"$4\" > \"$file\" ;;\n"
                              "esac\n",
                              share_file);
    g_assert_true (g_file_set_contents (fake_net, script, -1, NULL));
    g_assert_cmpint (g_chmod (fake_net, 0700), ==, 0);

    return dir;
}

static void
write_share_file (const char *file,
                  const char *name)
{
    g_autofree char *path = g_build_filename (fake_usershare_dir, file, NULL);
    g_autofree char *contents = g_strdup_printf ("path=/srv/%s\nsharename=%s\n", file, name);

    g_assert_true (g_file_set_contents (path, contents, -1, NULL));
}

/* The share in @file, or %NULL without one; the file goes. */
static NautilusUsershare *
take_share_file (const char *file)
{
    g_autofree char *path = g_build_filename (fake_usershare_dir, file, NULL);
    g_autofree char *contents = NULL;

    if (!g_file_get_contents (path, &contents, NULL, NULL))
    {
        return NULL;
    }
    g_assert_cmpint (g_unlink (path), ==, 0);

    return parse_share (contents);
}

static void
remove_share_file (const char *file)
{
    g_autofree char *path = g_build_filename (fake_usershare_dir, file, NULL);

    g_assert_cmpint (g_unlink (path), ==, 0);
}

/* Every share file is gone by now. */
static void
stop_fake_samba (char *dir)
{
    g_autofree char *calls = g_build_filename (dir, "calls", NULL);

    g_unlink (calls);
    g_assert_cmpint (g_unlink (fake_net), ==, 0);
    g_assert_cmpint (g_rmdir (fake_usershare_dir), ==, 0);
    g_assert_cmpint (g_rmdir (dir), ==, 0);
    g_clear_pointer (&fake_net, g_free);
    g_clear_pointer (&fake_usershare_dir, g_free);
    g_free (dir);
}

typedef struct
{
    gboolean done;
    GError *error;
} RenameResult;

static void
on_renamed (GObject      *source_object,
            GAsyncResult *result,
            gpointer      user_data)
{
    RenameResult *rename = user_data;

    nautilus_usershares_apply_finish (result, &rename->error);
    rename->done = TRUE;
}

/* Shares /srv/share as @new_name instead of @old_name; gives what net was
 * called for, and sets @error when the rename failed. */
static char *
rename_share (const char  *dir,
              const char  *old_name,
              const char  *new_name,
              GError     **error)
{
    g_autofree char *calls = g_build_filename (dir, "calls", NULL);
    NautilusUsershare wanted = { .name = (char *) new_name, .path = "/srv/share", .comment = "" };
    RenameResult rename = { FALSE, NULL };
    char *recorded = NULL;

    nautilus_usershares_apply_async (old_name, &wanted, on_renamed, &rename);
    while (!rename.done)
    {
        g_main_context_iteration (NULL, TRUE);
    }

    if (rename.error != NULL)
    {
        g_propagate_error (error, rename.error);
    }
    g_assert_true (g_file_get_contents (calls, &recorded, NULL, NULL));

    return recorded;
}

/* A rename adds the new name first; when the old one cannot go, the new one
 * goes again, so the folder is not shared under both names. */
static void
test_failed_rename_undone (void)
{
    char *dir = start_fake_samba ("\"$4\"");
    g_autoptr (GError) refusal = NULL;
    g_autofree char *calls = NULL;
    g_autoptr (NautilusUsershare) kept = NULL;

    write_share_file ("Old", "Old");
    calls = rename_share (dir, "Old", "New", &refusal);

    g_assert_error (refusal, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_cmpstr (refusal->message, ==, "net usershare delete: refused");
    g_assert_cmpstr (calls, ==, "add New\ndelete Old\ndelete New\n");
    g_assert_null (take_share_file ("New"));
    kept = take_share_file ("Old");
    g_assert_nonnull (kept);

    stop_fake_samba (dir);
}

/* Samba keeps both names in one file, so the new name replaced the old one
 * there: deleting the old name would delete the share just made. */
static void
assert_rename_in_one_file_keeps_share (const char *old_name,
                                       const char *new_name)
{
    char *dir = start_fake_samba ("one-file");
    g_autoptr (GError) error = NULL;
    g_autofree char *calls = NULL;
    g_autofree char *expected_calls = g_strdup_printf ("add %s\n", new_name);
    g_autoptr (NautilusUsershare) kept = NULL;

    write_share_file ("one-file", old_name);
    calls = rename_share (dir, old_name, new_name, &error);

    g_assert_no_error (error);
    g_assert_cmpstr (calls, ==, expected_calls);
    kept = take_share_file ("one-file");
    g_assert_nonnull (kept);
    g_assert_cmpstr (kept->name, ==, new_name);

    stop_fake_samba (dir);
}

/* The share list of the fake share directory, once read. */
static NautilusUsershares *
read_fake_shares (void)
{
    NautilusUsershares *shares = g_object_new (NAUTILUS_TYPE_USERSHARES, NULL);

    while (!nautilus_usershares_is_loaded (shares))
    {
        g_main_context_iteration (NULL, TRUE);
    }
    g_assert_no_error (nautilus_usershares_get_error (shares));

    return shares;
}

/* Samba lowers a Roman numeral, which is no letter: GLib's lower case leaves
 * it, in every locale. */
static void
test_rename_to_same_file_keeps_share (void)
{
    assert_rename_in_one_file_keeps_share ("Henry Ⅷ", "Henry ⅷ");
    /* A share saved again under its own name. */
    assert_rename_in_one_file_keeps_share ("Public", "Public");
}

static void
test_renamed_share_loses_old_name (void)
{
    char *dir = start_fake_samba ("\"$4\"");
    g_autoptr (GError) error = NULL;
    g_autofree char *calls = NULL;
    g_autoptr (NautilusUsershare) kept = NULL;

    write_share_file ("Former", "Former");
    calls = rename_share (dir, "Former", "New", &error);

    g_assert_no_error (error);
    g_assert_cmpstr (calls, ==, "add New\ndelete Former\n");
    g_assert_null (take_share_file ("Former"));
    kept = take_share_file ("New");
    g_assert_nonnull (kept);

    stop_fake_samba (dir);
}

/* A name is taken when Samba would keep it in another share's file, the
 * folder's own share aside. */
static void
test_name_taken_by_any_case (void)
{
    char *dir = start_fake_samba ("\"$4\"");
    g_autoptr (NautilusUsershares) shares = NULL;

    write_share_file ("henry", "Henry ⅷ");
    write_share_file ("strasse", "strasse");
    write_share_file ("straße", "Straße");
    shares = read_fake_shares ();

    g_assert_true (nautilus_usershares_name_taken (shares, "HENRY Ⅷ", NULL));
    g_assert_false (nautilus_usershares_name_taken (shares, "HENRY Ⅷ", "Henry ⅷ"));
    g_assert_true (nautilus_usershares_name_taken (shares, "STRASSE", "Straße"));
    g_assert_false (nautilus_usershares_name_taken (shares, "Straße", "Straße"));
    g_assert_false (nautilus_usershares_name_taken (shares, "Henry", NULL));

    g_clear_object (&shares);
    remove_share_file ("henry");
    remove_share_file ("strasse");
    remove_share_file ("straße");
    stop_fake_samba (dir);
}

/* Turkish lowers "I" to a dotless "ı"; Samba does not ask the locale. */
static void
test_turkish_locale (void)
{
    g_autofree char *locale = g_strdup (setlocale (LC_ALL, NULL));
    g_autoptr (NautilusUsershares) shares = NULL;
    char *dir;

    if (setlocale (LC_ALL, "tr_TR.UTF-8") == NULL)
    {
        g_test_skip ("the tr_TR.UTF-8 locale is not installed");
        return;
    }

    assert_rename_in_one_file_keeps_share ("files", "FILES");

    dir = start_fake_samba ("\"$4\"");
    write_share_file ("files", "files");
    shares = read_fake_shares ();
    g_assert_true (nautilus_usershares_name_taken (shares, "FILES", NULL));
    g_assert_false (nautilus_usershares_name_taken (shares, "FILES", "files"));
    g_clear_object (&shares);
    remove_share_file ("files");
    stop_fake_samba (dir);

    setlocale (LC_ALL, locale);
}

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/usershares/read-back", test_share_read_back);
    g_test_add_func ("/usershares/writable-only-for-everyone", test_writable_only_for_everyone);
    g_test_add_func ("/usershares/incomplete-share-refused", test_incomplete_share_refused);
    g_test_add_func ("/usershares/hostile-share-files-refused", test_hostile_share_files_refused);
    g_test_add_func ("/usershares/failed-rename-undone", test_failed_rename_undone);
    g_test_add_func ("/usershares/renamed-share-loses-old-name", test_renamed_share_loses_old_name);
    g_test_add_func ("/usershares/rename-to-same-file-keeps-share", test_rename_to_same_file_keeps_share);
    g_test_add_func ("/usershares/name-taken-by-any-case", test_name_taken_by_any_case);
    g_test_add_func ("/usershares/turkish-locale", test_turkish_locale);

    return g_test_run ();
}
