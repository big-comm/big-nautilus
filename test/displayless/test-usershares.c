#include <config.h>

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

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/usershares/read-back", test_share_read_back);
    g_test_add_func ("/usershares/writable-only-for-everyone", test_writable_only_for_everyone);
    g_test_add_func ("/usershares/incomplete-share-refused", test_incomplete_share_refused);
    g_test_add_func ("/usershares/hostile-share-files-refused", test_hostile_share_files_refused);

    return g_test_run ();
}
