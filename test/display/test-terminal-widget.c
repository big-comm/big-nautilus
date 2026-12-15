#include <nautilus-application.h>
#include <nautilus-file-utilities.h>
#include <nautilus-global-preferences.h>
#include <nautilus-resources.h>
#include <nautilus-tag-manager.h>
#include <nautilus-terminal-widget.h>
#include <nautilus-window.h>
#include <nautilus-window-slot.h>

#include <gio/gio.h>
#include <gtk/gtk.h>
#include <adwaita.h>
#include <glib/gstdio.h>
#include <vte/vte.h>

static void
drain_main_context (void)
{
    while (g_main_context_iteration (NULL, FALSE))
    {
    }
}

static void
spin_main_context (guint milliseconds)
{
    gint64 deadline = g_get_monotonic_time () + milliseconds * G_TIME_SPAN_MILLISECOND;

    do
    {
        drain_main_context ();
        g_usleep (1000);
    }
    while (g_get_monotonic_time () < deadline);
}

static void
test_terminal_dispose_during_spawn (void)
{
    g_autoptr (GFile) location = g_file_new_for_path (g_get_tmp_dir ());

    for (guint iteration = 0; iteration < 25; iteration++)
    {
        NautilusTerminalWidget *terminal =
            nautilus_terminal_widget_new_with_location (location);

        g_object_ref_sink (terminal);
        nautilus_terminal_widget_toggle_visible (terminal);
        gtk_widget_activate_action (GTK_WIDGET (terminal),
                                    "terminal.split-horizontal",
                                    NULL);
        gtk_widget_activate_action (GTK_WIDGET (terminal),
                                    "terminal.close-pane",
                                    NULL);
        g_object_unref (terminal);
        drain_main_context ();
    }

    drain_main_context ();
}

static void
test_slot_dispose_before_idle (void)
{
    for (guint iteration = 0; iteration < 25; iteration++)
    {
        NautilusWindowSlot *slot = nautilus_window_slot_new (NAUTILUS_MODE_BROWSE);

        g_object_ref_sink (slot);
        g_object_unref (slot);
    }

    drain_main_context ();
}

static GtkWidget *
find_widget_of_type (GtkWidget *root,
                     GType      type)
{
    if (G_TYPE_CHECK_INSTANCE_TYPE (root, type))
    {
        return root;
    }

    for (GtkWidget *child = gtk_widget_get_first_child (root);
         child != NULL;
         child = gtk_widget_get_next_sibling (child))
    {
        GtkWidget *found = find_widget_of_type (child, type);

        if (found != NULL)
        {
            return found;
        }
    }

    return NULL;
}

static VteTerminal *
find_vte_terminal (GtkWidget *widget)
{
    return VTE_TERMINAL (find_widget_of_type (widget, VTE_TYPE_TERMINAL));
}

typedef struct
{
    guint n_changes;
    GFile *location;
} DirectoryChanges;

static void
on_change_directory (NautilusTerminalWidget *terminal,
                     GFile                  *location,
                     gpointer                user_data)
{
    DirectoryChanges *changes = user_data;

    changes->n_changes++;
    g_set_object (&changes->location, location);
}

/* What a shell prints at its prompt to say where it is. */
static void
report_directory (VteTerminal *vte,
                  const char  *uri)
{
    g_autofree char *sequence = g_strdup_printf ("\033]7;%s\007", uri);

    vte_terminal_feed (vte, sequence, -1);
}

static void
assert_reported_as (VteTerminal      *vte,
                    DirectoryChanges *changes,
                    const char       *uri,
                    const char       *expected_path)
{
    guint before = changes->n_changes;

    report_directory (vte, uri);

    if (expected_path == NULL)
    {
        /* VTE takes what it is fed in on its own time. */
        spin_main_context (400);
        g_assert_cmpuint (changes->n_changes, ==, before);
    }
    else
    {
        g_autofree char *path = NULL;

        for (guint i = 0; i < 100 && changes->n_changes == before; i++)
        {
            spin_main_context (50);
        }

        g_assert_cmpuint (changes->n_changes, ==, before + 1);
        path = g_file_get_path (changes->location);
        g_assert_cmpstr (path, ==, expected_path);
    }
}

/* The folder a shell reports moves the file manager, whatever characters are
 * in its name, and only when it is a folder of this machine. */
static void
test_reported_directory_reaches_file_manager (void)
{
    g_autoptr (GFile) location = g_file_new_for_path (g_get_tmp_dir ());
    NautilusTerminalWidget *terminal = nautilus_terminal_widget_new_with_location (location);
    DirectoryChanges changes = { 0 };
    VteTerminal *vte;

    g_object_ref_sink (terminal);
    vte = find_vte_terminal (GTK_WIDGET (terminal));
    g_assert_nonnull (vte);
    g_signal_connect (terminal, "change-directory", G_CALLBACK (on_change_directory), &changes);

    assert_reported_as (vte, &changes, "file:///usr", "/usr");
    /* Where the file manager already is: nothing to do. */
    assert_reported_as (vte, &changes, "file:///usr/", NULL);
    assert_reported_as (vte, &changes, "file://localhost/opt", "/opt");

    /* As the hooks of the widget print it: only the '%' encoded. */
    assert_reported_as (vte, &changes, "file:///var/C#/src", "/var/C#/src");
    assert_reported_as (vte, &changes, "file:///var/what?/now", "/var/what?/now");
    assert_reported_as (vte, &changes, "file:///var/nv 100%25/a%2520b", "/var/nv 100%/a%20b");
    /* As fish and vte.sh print it: all of it encoded. */
    assert_reported_as (vte, &changes, "file:///var/C%23/src%20x", "/var/C#/src x");

    /* An ssh typed by hand, with a remote shell that reports its folder:
     * /etc over there is not /etc here. */
    assert_reported_as (vte, &changes, "file://some-other-machine.example/etc", NULL);
    assert_reported_as (vte, &changes, "sftp://some-other-machine.example/etc", NULL);

    g_clear_object (&changes.location);
    g_object_unref (terminal);
    drain_main_context ();
}

/* Opening the terminal while looking at the trash starts a shell somewhere
 * else, since the trash is no folder to be in. That must not move the file
 * manager out of the trash. */
static void
test_shell_start_keeps_virtual_location (void)
{
    g_autoptr (GFile) trash = g_file_new_for_uri ("trash:///");
    NautilusTerminalWidget *terminal = nautilus_terminal_widget_new_with_location (trash);
    GtkWindow *window = GTK_WINDOW (gtk_window_new ());
    DirectoryChanges changes = { 0 };
    VteTerminal *vte;

    g_object_ref_sink (window);
    gtk_window_set_child (window, GTK_WIDGET (terminal));
    gtk_window_present (window);
    g_signal_connect (terminal, "change-directory", G_CALLBACK (on_change_directory), &changes);

    nautilus_terminal_widget_toggle_visible (terminal);
    /* Long enough for the shell to draw its first prompt. */
    spin_main_context (1500);
    g_assert_cmpuint (changes.n_changes, ==, 0);

    /* A "cd" typed by the user afterwards still counts. */
    vte = find_vte_terminal (GTK_WIDGET (terminal));
    g_assert_nonnull (vte);
    assert_reported_as (vte, &changes, "file:///usr/share", "/usr/share");

    g_clear_object (&changes.location);
    gtk_window_destroy (window);
    g_object_unref (window);
    spin_main_context (100);
}

/* Where the shell in @vte last said it is. */
static char *
reported_directory (VteTerminal *vte)
{
    g_autoptr (GUri) uri = vte_terminal_ref_termprop_uri (vte, VTE_TERMPROP_CURRENT_DIRECTORY_URI);

    return uri != NULL ? g_uri_unescape_string (g_uri_get_path (uri), NULL) : NULL;
}

static void
wait_for_reported_directory (VteTerminal *vte,
                             const char  *expected_path)
{
    g_autofree char *path = reported_directory (vte);

    for (guint i = 0; i < 200 && g_strcmp0 (path, expected_path) != 0; i++)
    {
        spin_main_context (50);
        g_free (path);
        path = reported_directory (vte);
    }

    g_assert_cmpstr (path, ==, expected_path);
}

/* Browsing on a server while a program runs in its shell: the "cd" waits for
 * the prompt, as the keystrokes would be input to that program, in every way
 * of following the folders, and a command is known to run in each of them. ssh
 * is stood in for by a script that runs the remote side here with @shell, as
 * sshd would with the login shell of the account. */
static void
assert_remote_command_delays_directory_change (const char *shell)
{
    const struct
    {
        NautilusTerminalSyncMode mode;
        gboolean terminal_follows;
        gboolean file_manager_follows;
        const char *bash_profile;
    } modes[] =
    {
        { NAUTILUS_TERMINAL_SYNC_BOTH, TRUE, TRUE, NULL },
        { NAUTILUS_TERMINAL_SYNC_FM_TO_TERM, TRUE, FALSE, NULL },
        { NAUTILUS_TERMINAL_SYNC_TERM_TO_FM, FALSE, TRUE, NULL },
        { NAUTILUS_TERMINAL_SYNC_NONE, FALSE, FALSE, NULL },
        /* A server where PS0 is not set, as bash leaves it, and whose login
         * file makes an unset variable an error. */
        { NAUTILUS_TERMINAL_SYNC_BOTH, TRUE, TRUE, "unset PS0\nset -u\n" },
    };
    g_autofree char *root = g_dir_make_tmp ("nautilus-terminal-remote-XXXXXX", NULL);
    /* Where the tests are built: a temporary directory may not let a program
     * run from it. */
    g_autofree char *stand_in_dir = g_mkdtemp (g_test_build_filename (G_TEST_BUILT,
                                                                      "nautilus-terminal-ssh-XXXXXX",
                                                                      NULL));
    g_autofree char *stand_in = g_build_filename (stand_in_dir, "ssh", NULL);
    g_autofree char *first_path = g_build_filename (root, "first", NULL);
    g_autofree char *second_path = g_build_filename (root, "second", NULL);
    g_autofree char *third_path = g_build_filename (root, "third", NULL);
    g_autofree char *typed_path = g_build_filename (root, "typed", NULL);
    g_autofree char *bash_profile = g_build_filename (g_getenv ("HOME"), ".bash_profile", NULL);
    g_autofree char *first_uri = g_strconcat ("sftp://server.invalid", first_path, NULL);
    g_autofree char *second_uri = g_strconcat ("sftp://server.invalid", second_path, NULL);
    g_autofree char *third_uri = g_strconcat ("sftp://server.invalid", third_path, NULL);
    g_autofree char *run_cat = g_strdup_printf ("cat > '%s'\r", typed_path);
    g_autofree char *run_cd = g_strdup_printf ("cd '%s'\r", third_path);
    g_autofree char *old_path = g_strdup (g_getenv ("PATH"));
    g_autofree char *old_shell = g_strdup (g_getenv ("SHELL"));
    g_autofree char *path_with_stand_in = g_strconcat (stand_in_dir, ":", old_path, NULL);
    g_autoptr (GFile) first_location = g_file_new_for_uri (first_uri);
    g_autoptr (GFile) second_location = g_file_new_for_uri (second_uri);

    g_assert_nonnull (root);
    g_assert_nonnull (stand_in_dir);
    g_assert_cmpint (g_mkdir (first_path, 0700), ==, 0);
    g_assert_cmpint (g_mkdir (second_path, 0700), ==, 0);
    g_assert_cmpint (g_mkdir (third_path, 0700), ==, 0);
    g_assert_true (g_file_set_contents (stand_in,
                                        "#!/bin/sh\n"
                                        /* ssh does not carry it over, and with
                                         * it the login files of this machine
                                         * install the marks of vte.sh. */
                                        "unset VTE_VERSION\n"
                                        "for remote_command; do :; done\n"
                                        "exec \"$SHELL\" -c \"$remote_command\"\n",
                                        -1, NULL));
    g_assert_cmpint (g_chmod (stand_in, 0700), ==, 0);
    g_setenv ("PATH", path_with_stand_in, TRUE);
    g_setenv ("SHELL", shell, TRUE);

    for (guint m = 0; m < G_N_ELEMENTS (modes); m++)
    {
        g_autofree char *typed = NULL;
        g_autofree char *where = NULL;
        DirectoryChanges changes = { 0 };
        NautilusTerminalWidget *terminal;
        GtkWindow *window;
        VteTerminal *vte;

        g_test_message ("sync mode %d", modes[m].mode);
        if (modes[m].bash_profile != NULL)
        {
            g_assert_true (g_file_set_contents (bash_profile, modes[m].bash_profile, -1, NULL));
        }

        terminal = nautilus_terminal_widget_new_with_location (first_location);
        window = GTK_WINDOW (gtk_window_new ());
        g_object_ref_sink (window);
        gtk_window_set_child (window, GTK_WIDGET (terminal));
        gtk_window_present (window);
        g_signal_connect (terminal, "change-directory", G_CALLBACK (on_change_directory), &changes);
        g_assert_true (gtk_widget_activate_action (GTK_WIDGET (terminal),
                                                   "terminal.manual-ssh-connect",
                                                   "(sssi)",
                                                   "server.invalid", "", "",
                                                   modes[m].mode));
        nautilus_terminal_widget_toggle_visible (terminal);
        vte = find_vte_terminal (GTK_WIDGET (terminal));
        g_assert_nonnull (vte);
        wait_for_reported_directory (vte, first_path);

        vte_terminal_feed_child (vte, run_cat, -1);
        for (guint j = 0; j < 200 && !g_file_test (typed_path, G_FILE_TEST_EXISTS); j++)
        {
            spin_main_context (50);
        }
        g_assert_true (g_file_test (typed_path, G_FILE_TEST_EXISTS));
        /* The start mark comes through the terminal, which the widget
         * reads later than cat makes its file. */
        for (guint j = 0; j < 200 && !nautilus_terminal_widget_is_command_running (terminal); j++)
        {
            spin_main_context (50);
        }
        g_assert_true (nautilus_terminal_widget_is_command_running (terminal));

        nautilus_terminal_widget_set_current_location (terminal, second_location);
        spin_main_context (500);
        g_assert_true (g_file_get_contents (typed_path, &typed, NULL, NULL));
        g_assert_cmpstr (typed, ==, "");
        g_assert_true (nautilus_terminal_widget_is_command_running (terminal));
        g_assert_true (nautilus_terminal_widget_close_interrupts_command (terminal));

        /* End of input for cat, and the shell is back. */
        vte_terminal_feed_child (vte, "\004", -1);
        if (modes[m].terminal_follows)
        {
            wait_for_reported_directory (vte, second_path);
        }
        else
        {
            for (guint j = 0; j < 200 && nautilus_terminal_widget_is_command_running (terminal); j++)
            {
                spin_main_context (50);
            }
            spin_main_context (500);
            where = reported_directory (vte);
            g_assert_cmpstr (where, ==, first_path);
        }
        g_assert_false (nautilus_terminal_widget_is_command_running (terminal));
        g_assert_cmpuint (changes.n_changes, ==, 0);

        /* A "cd" typed by the user in the remote shell. */
        vte_terminal_feed_child (vte, run_cd, -1);
        wait_for_reported_directory (vte, third_path);
        spin_main_context (200);
        if (modes[m].file_manager_follows)
        {
            g_autofree char *uri = NULL;

            g_assert_cmpuint (changes.n_changes, ==, 1);
            uri = g_file_get_uri (changes.location);
            g_assert_cmpstr (uri, ==, third_uri);
        }
        else
        {
            g_assert_cmpuint (changes.n_changes, ==, 0);
        }

        g_clear_object (&changes.location);
        gtk_window_destroy (window);
        g_object_unref (window);
        spin_main_context (100);
        g_assert_cmpint (g_unlink (typed_path), ==, 0);
        if (modes[m].bash_profile != NULL)
        {
            g_assert_cmpint (g_unlink (bash_profile), ==, 0);
        }
    }

    g_setenv ("PATH", old_path, TRUE);
    if (old_shell != NULL)
    {
        g_setenv ("SHELL", old_shell, TRUE);
    }
    else
    {
        g_unsetenv ("SHELL");
    }
    g_assert_cmpint (g_unlink (stand_in), ==, 0);
    g_assert_cmpint (g_rmdir (stand_in_dir), ==, 0);
    g_assert_cmpint (g_rmdir (first_path), ==, 0);
    g_assert_cmpint (g_rmdir (second_path), ==, 0);
    g_assert_cmpint (g_rmdir (third_path), ==, 0);
    g_assert_cmpint (g_rmdir (root), ==, 0);
}

static guint n_remote_shells_run = 0;

static void
test_remote_command_delays_directory_change (gconstpointer data)
{
    const char *shell_name = data;
    g_autofree char *shell = g_find_program_in_path (shell_name);

    if (shell == NULL)
    {
        g_test_skip_printf ("%s is not installed", shell_name);
        return;
    }

    assert_remote_command_delays_directory_change (shell);
    n_remote_shells_run++;
}

/* With none of its shells installed the remote side was not run at all. */
static void
test_remote_side_ran (void)
{
    g_assert_cmpuint (n_remote_shells_run, >, 0);
}

static GtkWindow *
create_live_slot_window (GFile *location)
{
    GtkWindow *window = GTK_WINDOW (gtk_window_new ());
    NautilusWindowSlot *slot = nautilus_window_slot_new (NAUTILUS_MODE_BROWSE);

    g_object_ref_sink (window);
    gtk_window_set_child (window, GTK_WIDGET (slot));
    gtk_window_present (window);
    nautilus_window_slot_open_location_full (slot, location, NULL);
    nautilus_window_slot_toggle_terminal (slot);

    return window;
}

static void
test_live_slots_dispose_with_vte_children (void)
{
    g_autofree gchar *first_path = g_build_filename (g_get_tmp_dir (),
                                                      "nautilus-terminal-live-a",
                                                      NULL);
    g_autofree gchar *second_path = g_build_filename (g_get_tmp_dir (),
                                                       "nautilus-terminal-live-b",
                                                       NULL);
    g_autoptr (GFile) first_location = NULL;
    g_autoptr (GFile) second_location = NULL;

    g_assert_cmpint (g_mkdir_with_parents (first_path, 0700), ==, 0);
    g_assert_cmpint (g_mkdir_with_parents (second_path, 0700), ==, 0);
    first_location = g_file_new_for_path (first_path);
    second_location = g_file_new_for_path (second_path);

    for (guint iteration = 0; iteration < 25; iteration++)
    {
        GtkWindow *first_window = create_live_slot_window (first_location);
        GtkWindow *second_window = create_live_slot_window (second_location);
        NautilusWindowSlot *first_slot = NAUTILUS_WINDOW_SLOT (
            gtk_window_get_child (first_window));
        NautilusWindowSlot *second_slot = NAUTILUS_WINDOW_SLOT (
            gtk_window_get_child (second_window));

        spin_main_context (100);
        nautilus_window_slot_open_location_full (first_slot, second_location, NULL);
        nautilus_window_slot_open_location_full (second_slot, first_location, NULL);
        spin_main_context (50);

        nautilus_window_slot_toggle_terminal (first_slot);
        nautilus_window_slot_toggle_terminal (second_slot);
        gtk_window_destroy (first_window);
        gtk_window_destroy (second_window);
        g_object_unref (first_window);
        g_object_unref (second_window);
        spin_main_context (50);
    }

    drain_main_context ();
    g_assert_cmpint (g_rmdir (first_path), ==, 0);
    g_assert_cmpint (g_rmdir (second_path), ==, 0);
}

static NautilusWindowSlot *
get_active_slot (NautilusWindow *window)
{
    NautilusWindowSlot *slot = NULL;

    g_object_get (window, "active-slot", &slot, NULL);

    return slot;
}

static void
test_split_pane_sync_navigation (void)
{
    const gchar *stress_first = g_getenv ("NAUTILUS_TERMINAL_STRESS_LOCATION_A");
    const gchar *stress_second = g_getenv ("NAUTILUS_TERMINAL_STRESS_LOCATION_B");
    g_autofree gchar *temporary_first = NULL;
    g_autofree gchar *temporary_second = NULL;
    g_autoptr (GFile) first_location = NULL;
    g_autoptr (GFile) second_location = NULL;
    gboolean remove_temporary_locations = stress_first == NULL || stress_second == NULL;

    if (remove_temporary_locations)
    {
        temporary_first = g_build_filename (g_get_tmp_dir (),
                                             "nautilus-terminal-split-a",
                                             NULL);
        temporary_second = g_build_filename (g_get_tmp_dir (),
                                              "nautilus-terminal-split-b",
                                              NULL);
        g_assert_cmpint (g_mkdir_with_parents (temporary_first, 0700), ==, 0);
        g_assert_cmpint (g_mkdir_with_parents (temporary_second, 0700), ==, 0);
        stress_first = temporary_first;
        stress_second = temporary_second;
    }

    first_location = g_file_new_for_path (stress_first);
    second_location = g_file_new_for_path (stress_second);

    for (guint iteration = 0; iteration < 25; iteration++)
    {
        NautilusWindow *window = nautilus_window_new ();
        g_autoptr (NautilusWindowSlot) slot = NULL;
        NautilusTerminalWidget *terminal;

        g_object_ref_sink (window);
        nautilus_window_open_location_full (window, first_location, 0, NULL);
        spin_main_context (100);
        slot = get_active_slot (window);
        g_assert_nonnull (slot);
        nautilus_window_slot_toggle_terminal (slot);
        spin_main_context (100);

        terminal = NAUTILUS_TERMINAL_WIDGET (find_widget_of_type (GTK_WIDGET (slot),
                                                                  NAUTILUS_TYPE_TERMINAL_WIDGET));
        g_assert_nonnull (terminal);
        g_assert_true (gtk_widget_activate_action (GTK_WIDGET (terminal),
                                                   "terminal.split-horizontal",
                                                   NULL));
        spin_main_context (100);

        for (guint navigation = 0; navigation < 3; navigation++)
        {
            nautilus_window_slot_open_location_full (slot, second_location, NULL);
            spin_main_context (50);
            nautilus_window_slot_open_location_full (slot, first_location, NULL);
            spin_main_context (50);
        }

        gtk_window_destroy (GTK_WINDOW (window));
        g_object_unref (window);
        spin_main_context (100);
    }

    drain_main_context ();
    if (remove_temporary_locations)
    {
        g_assert_cmpint (g_rmdir (temporary_first), ==, 0);
        g_assert_cmpint (g_rmdir (temporary_second), ==, 0);
    }
}

static void
test_window_tabs_dispose_with_vte_children (void)
{
    g_autofree gchar *first_path = g_build_filename (g_get_tmp_dir (),
                                                      "nautilus-terminal-tabs-a",
                                                      NULL);
    g_autofree gchar *second_path = g_build_filename (g_get_tmp_dir (),
                                                       "nautilus-terminal-tabs-b",
                                                       NULL);
    g_autoptr (GFile) first_location = NULL;
    g_autoptr (GFile) second_location = NULL;

    g_assert_cmpint (g_mkdir_with_parents (first_path, 0700), ==, 0);
    g_assert_cmpint (g_mkdir_with_parents (second_path, 0700), ==, 0);
    first_location = g_file_new_for_path (first_path);
    second_location = g_file_new_for_path (second_path);

    for (guint iteration = 0; iteration < 25; iteration++)
    {
        NautilusWindow *window = nautilus_window_new ();
        g_autoptr (NautilusWindowSlot) first_slot = NULL;
        g_autoptr (NautilusWindowSlot) second_slot = NULL;

        g_object_ref_sink (window);
        nautilus_window_open_location_full (window, first_location, 0, NULL);
        spin_main_context (50);
        first_slot = get_active_slot (window);
        g_assert_nonnull (first_slot);
        nautilus_window_slot_toggle_terminal (first_slot);

        nautilus_window_open_location_full (window,
                                            second_location,
                                            NAUTILUS_OPEN_FLAG_NEW_TAB,
                                            NULL);
        spin_main_context (50);
        second_slot = get_active_slot (window);
        g_assert_nonnull (second_slot);
        g_assert_true (first_slot != second_slot);
        nautilus_window_slot_toggle_terminal (second_slot);

        g_object_set (window, "active-slot", first_slot, NULL);
        nautilus_window_slot_open_location_full (first_slot, second_location, NULL);
        g_object_set (window, "active-slot", second_slot, NULL);
        nautilus_window_slot_open_location_full (second_slot, first_location, NULL);
        spin_main_context (50);

        gtk_window_destroy (GTK_WINDOW (window));
        g_object_unref (window);
        spin_main_context (50);
    }

    drain_main_context ();
    g_assert_cmpint (g_rmdir (first_path), ==, 0);
    g_assert_cmpint (g_rmdir (second_path), ==, 0);
}

static GtkWidget *
find_button (GtkWidget  *root,
             const char *label)
{
    if (GTK_IS_BUTTON (root) &&
        g_strcmp0 (gtk_button_get_label (GTK_BUTTON (root)), label) == 0)
    {
        return root;
    }

    for (GtkWidget *child = gtk_widget_get_first_child (root);
         child != NULL;
         child = gtk_widget_get_next_sibling (child))
    {
        GtkWidget *found = find_button (child, label);

        if (found != NULL)
        {
            return found;
        }
    }

    return NULL;
}

/* Shows the terminal of @slot and leaves a command running in it. */
static void
run_command_in_terminal (NautilusWindowSlot *slot,
                         const char         *started_path)
{
    g_autofree char *command = g_strdup_printf ("printf started > '%s'; sleep 300\r", started_path);
    VteTerminal *vte;

    nautilus_window_slot_toggle_terminal (slot);
    /* Long enough for the terminal to have a child to type to. */
    spin_main_context (500);
    vte = find_vte_terminal (GTK_WIDGET (slot));
    g_assert_nonnull (vte);
    vte_terminal_feed_child (vte, command, -1);
    for (guint i = 0; i < 300 && !g_file_test (started_path, G_FILE_TEST_EXISTS); i++)
    {
        spin_main_context (50);
    }
    g_assert_true (g_file_test (started_path, G_FILE_TEST_EXISTS));
    g_assert_cmpint (g_unlink (started_path), ==, 0);
    spin_main_context (200);
}

/* The question asked before closing, answered with the button named @label. */
static void
answer_close_question (NautilusWindow *window,
                       const char     *label)
{
    AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
    GtkWidget *button;

    g_assert_true (ADW_IS_ALERT_DIALOG (dialog));
    button = find_button (GTK_WIDGET (dialog), label);
    g_assert_nonnull (button);
    g_assert_true (gtk_widget_activate (button));
    spin_main_context (600);
}

/* Closing a tab or a window ends what runs in its terminal, so it asks first,
 * and only then: a shell at its prompt is closed as before. */
static void
test_closing_asks_while_command_runs (void)
{
    g_autofree char *root = g_dir_make_tmp ("nautilus-terminal-close-XXXXXX", NULL);
    g_autofree char *started_path = g_build_filename (root, "started", NULL);
    g_autoptr (GFile) location = g_file_new_for_path (root);
    NautilusWindow *window = nautilus_window_new ();
    g_autoptr (NautilusWindowSlot) idle_slot = NULL;
    g_autoptr (NautilusWindowSlot) first_slot = NULL;
    g_autoptr (NautilusWindowSlot) second_slot = NULL;
    AdwTabView *tab_view;

    g_object_ref_sink (window);
    gtk_window_present (GTK_WINDOW (window));
    nautilus_window_open_location_full (window, location, 0, NULL);
    spin_main_context (100);
    first_slot = get_active_slot (window);
    nautilus_window_open_location_full (window, location, NAUTILUS_OPEN_FLAG_NEW_TAB, NULL);
    spin_main_context (100);
    second_slot = get_active_slot (window);
    nautilus_window_open_location_full (window, location, NAUTILUS_OPEN_FLAG_NEW_TAB, NULL);
    spin_main_context (100);
    idle_slot = get_active_slot (window);
    tab_view = ADW_TAB_VIEW (find_widget_of_type (GTK_WIDGET (window), ADW_TYPE_TAB_VIEW));
    g_assert_cmpint (adw_tab_view_get_n_pages (tab_view), ==, 3);

    /* A shell at its prompt. */
    nautilus_window_slot_toggle_terminal (idle_slot);
    spin_main_context (1500);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (window), "win.close-current-view", NULL));
    spin_main_context (300);
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
    g_assert_cmpint (adw_tab_view_get_n_pages (tab_view), ==, 2);

    /* A tab with a command running: asked, kept, asked again, closed. */
    g_object_set (window, "active-slot", first_slot, NULL);
    run_command_in_terminal (first_slot, started_path);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (window), "win.close-current-view", NULL));
    spin_main_context (300);
    answer_close_question (window, "_Cancel");
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
    g_assert_cmpint (adw_tab_view_get_n_pages (tab_view), ==, 2);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (window), "win.close-current-view", NULL));
    spin_main_context (300);
    answer_close_question (window, "Close _Tab");
    g_assert_cmpint (adw_tab_view_get_n_pages (tab_view), ==, 1);

    /* The window, by its last tab and by its close button: asked each time. */
    run_command_in_terminal (second_slot, started_path);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (window), "win.close-current-view", NULL));
    spin_main_context (300);
    answer_close_question (window, "_Cancel");
    g_assert_nonnull (gtk_window_get_application (GTK_WINDOW (window)));
    g_assert_cmpint (adw_tab_view_get_n_pages (tab_view), ==, 1);
    gtk_window_close (GTK_WINDOW (window));
    spin_main_context (300);
    g_assert_nonnull (gtk_window_get_application (GTK_WINDOW (window)));
    answer_close_question (window, "Close _Window");
    /* A window that closed has left the application. */
    g_assert_null (gtk_window_get_application (GTK_WINDOW (window)));

    g_object_unref (window);
    spin_main_context (100);
    g_assert_cmpint (g_rmdir (root), ==, 0);
}

/* Closing the other tabs asks once for all of them, not once for each tab
 * with a command running. */
static void
test_closing_other_tabs_asks_once (void)
{
    g_autofree char *root = g_dir_make_tmp ("nautilus-terminal-tabs-XXXXXX", NULL);
    g_autofree char *started_path = g_build_filename (root, "started", NULL);
    g_autoptr (GFile) location = g_file_new_for_path (root);
    NautilusWindow *window = nautilus_window_new ();
    AdwTabView *tab_view;

    g_object_ref_sink (window);
    gtk_window_present (GTK_WINDOW (window));
    nautilus_window_open_location_full (window, location, 0, NULL);
    spin_main_context (100);
    run_command_in_terminal (get_active_slot (window), started_path);
    nautilus_window_open_location_full (window, location, NAUTILUS_OPEN_FLAG_NEW_TAB, NULL);
    spin_main_context (100);
    run_command_in_terminal (get_active_slot (window), started_path);
    nautilus_window_open_location_full (window, location, NAUTILUS_OPEN_FLAG_NEW_TAB, NULL);
    spin_main_context (100);
    tab_view = ADW_TAB_VIEW (find_widget_of_type (GTK_WIDGET (window), ADW_TYPE_TAB_VIEW));
    g_assert_cmpint (adw_tab_view_get_n_pages (tab_view), ==, 3);

    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (window), "win.close-other-tabs", NULL));
    spin_main_context (300);
    answer_close_question (window, "_Cancel");
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
    g_assert_cmpint (adw_tab_view_get_n_pages (tab_view), ==, 3);

    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (window), "win.close-other-tabs", NULL));
    spin_main_context (300);
    answer_close_question (window, "Close _Other Tabs");
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
    g_assert_cmpint (adw_tab_view_get_n_pages (tab_view), ==, 1);

    gtk_window_close (GTK_WINDOW (window));
    spin_main_context (300);
    g_assert_null (gtk_window_get_application (GTK_WINDOW (window)));
    g_object_unref (window);
    spin_main_context (100);
    g_assert_cmpint (g_rmdir (root), ==, 0);
}

/* Quitting ends what runs in every window, so it asks once, before any window
 * closes, and a refusal keeps them all. */
static void
test_quitting_asks_while_command_runs (void)
{
    g_autofree char *root = g_dir_make_tmp ("nautilus-terminal-quit-XXXXXX", NULL);
    g_autofree char *started_path = g_build_filename (root, "started", NULL);
    g_autoptr (GFile) location = g_file_new_for_path (root);
    GActionGroup *application = G_ACTION_GROUP (g_application_get_default ());
    NautilusWindow *busy_window = nautilus_window_new ();
    NautilusWindow *idle_window = nautilus_window_new ();
    NautilusWindow *lone_window;
    NautilusWindow *asked_window;

    g_object_ref_sink (busy_window);
    g_object_ref_sink (idle_window);
    gtk_window_present (GTK_WINDOW (busy_window));
    nautilus_window_open_location_full (busy_window, location, 0, NULL);
    gtk_window_present (GTK_WINDOW (idle_window));
    nautilus_window_open_location_full (idle_window, location, 0, NULL);
    spin_main_context (100);
    run_command_in_terminal (get_active_slot (busy_window), started_path);

    g_action_group_activate_action (application, "quit", NULL);
    spin_main_context (300);
    g_assert_nonnull (gtk_window_get_application (GTK_WINDOW (busy_window)));
    g_assert_nonnull (gtk_window_get_application (GTK_WINDOW (idle_window)));
    asked_window = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (busy_window)) != NULL
                   ? busy_window
                   : idle_window;
    answer_close_question (asked_window, "_Cancel");
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (busy_window)));
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (idle_window)));
    g_assert_nonnull (gtk_window_get_application (GTK_WINDOW (busy_window)));
    g_assert_nonnull (gtk_window_get_application (GTK_WINDOW (idle_window)));

    g_action_group_activate_action (application, "quit", NULL);
    spin_main_context (300);
    g_assert_nonnull (gtk_window_get_application (GTK_WINDOW (idle_window)));
    answer_close_question (asked_window, "_Quit");
    /* A window that closed has left the application. */
    g_assert_null (gtk_window_get_application (GTK_WINDOW (busy_window)));
    g_assert_null (gtk_window_get_application (GTK_WINDOW (idle_window)));

    g_object_unref (busy_window);
    g_object_unref (idle_window);

    /* With nothing running, a dialog open in a window does not hold it. */
    lone_window = nautilus_window_new ();
    g_object_ref_sink (lone_window);
    gtk_window_present (GTK_WINDOW (lone_window));
    nautilus_window_open_location_full (lone_window, location, 0, NULL);
    spin_main_context (100);
    nautilus_window_show_about_dialog (lone_window);
    spin_main_context (300);
    g_assert_nonnull (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (lone_window)));
    g_action_group_activate_action (application, "quit", NULL);
    spin_main_context (300);
    g_assert_null (gtk_window_get_application (GTK_WINDOW (lone_window)));

    g_object_unref (lone_window);
    spin_main_context (100);
    g_assert_cmpint (g_rmdir (root), ==, 0);
}

int
main (int   argc,
      char *argv[])
{
    g_autoptr (NautilusApplication) app = NULL;
    g_autoptr (NautilusTagManager) tag_manager = NULL;
    g_autoptr (GSettings) settings = NULL;
    g_autofree gchar *test_root = NULL;
    g_autofree gchar *config_dir = NULL;
    g_autofree gchar *data_dir = NULL;
    g_autofree gchar *cache_dir = NULL;

    test_root = g_dir_make_tmp ("nautilus-terminal-test-XXXXXX", NULL);
    g_assert_nonnull (test_root);
    config_dir = g_build_filename (test_root, "config", NULL);
    data_dir = g_build_filename (test_root, "data", NULL);
    cache_dir = g_build_filename (test_root, "cache", NULL);
    g_assert_cmpint (g_mkdir_with_parents (config_dir, 0700), ==, 0);
    g_assert_cmpint (g_mkdir_with_parents (data_dir, 0700), ==, 0);
    g_assert_cmpint (g_mkdir_with_parents (cache_dir, 0700), ==, 0);
    g_setenv ("HOME", test_root, TRUE);
    g_setenv ("XDG_CONFIG_HOME", config_dir, TRUE);
    g_setenv ("XDG_DATA_HOME", data_dir, TRUE);
    g_setenv ("XDG_CACHE_HOME", cache_dir, TRUE);
    g_setenv ("GSETTINGS_BACKEND", "memory", TRUE);

    g_test_init (&argc, &argv, NULL);
    nautilus_register_resource ();
    nautilus_ensure_extension_points ();
    tag_manager = nautilus_tag_manager_new_dummy ();
    app = nautilus_application_new ();
    g_application_set_flags (G_APPLICATION (app),
                             g_application_get_flags (G_APPLICATION (app)) |
                             G_APPLICATION_NON_UNIQUE);
    {
        /* Starting up, the portal helper warns when the compositor is not
         * GNOME Shell, which on any other compositor is the truth and costs
         * the terminal nothing. Fatal again for everything the tests do. */
        GLogLevelFlags fatal = g_log_set_always_fatal (G_LOG_FATAL_MASK);

        g_assert_true (g_application_register (G_APPLICATION (app), NULL, NULL));
        g_log_set_always_fatal (fatal);
    }
    adw_init ();

    settings = g_settings_new ("org.gnome.nautilus.terminal");
    g_settings_set_boolean (settings, "visible", FALSE);
    g_settings_set_string (settings, "local-sync-mode", "both");

    g_test_add_func ("/terminal/dispose-during-spawn",
                     test_terminal_dispose_during_spawn);
    g_test_add_func ("/terminal/slot-dispose-before-idle",
                     test_slot_dispose_before_idle);
    g_test_add_func ("/terminal/live-slots-dispose-with-vte-children",
                     test_live_slots_dispose_with_vte_children);
    g_test_add_func ("/terminal/window-tabs-dispose-with-vte-children",
                     test_window_tabs_dispose_with_vte_children);
    g_test_add_func ("/terminal/split-pane-sync-navigation",
                     test_split_pane_sync_navigation);
    g_test_add_func ("/terminal/reported-directory-reaches-file-manager",
                     test_reported_directory_reaches_file_manager);
    g_test_add_func ("/terminal/shell-start-keeps-virtual-location",
                     test_shell_start_keeps_virtual_location);
    g_test_add_func ("/terminal/closing-asks-while-command-runs",
                     test_closing_asks_while_command_runs);
    g_test_add_func ("/terminal/closing-other-tabs-asks-once",
                     test_closing_other_tabs_asks_once);
    g_test_add_func ("/terminal/quitting-asks-while-command-runs",
                     test_quitting_asks_while_command_runs);
    g_test_add_data_func ("/terminal/remote-command-delays-directory-change/bash", "bash",
                          test_remote_command_delays_directory_change);
    g_test_add_data_func ("/terminal/remote-command-delays-directory-change/zsh", "zsh",
                          test_remote_command_delays_directory_change);
    g_test_add_data_func ("/terminal/remote-command-delays-directory-change/fish", "fish",
                          test_remote_command_delays_directory_change);
    g_test_add_func ("/terminal/remote-command-delays-directory-change/ran",
                     test_remote_side_ran);

    return g_test_run ();
}
