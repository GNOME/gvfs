#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include "metatree.h"

static void
test_has_path_and_noop_remove (void)
{
  g_autofree char *tmpdir = NULL;
  g_autofree char *tree_file = NULL;
  MetaTree *tree;
  GError *error = NULL;
  struct stat st_before, st_after;
  gboolean changed;
  int i;

  tmpdir = g_dir_make_tmp ("gvfs-metatree-test-XXXXXX", &error);
  g_assert_no_error (error);
  g_assert_nonnull (tmpdir);

  tree_file = g_build_filename (tmpdir, "test-tree", NULL);
  tree = meta_tree_open (tree_file, TRUE);
  g_assert_nonnull (tree);

  /* Empty tree has no paths */
  g_assert_false (meta_tree_has_path (tree, "/"));
  g_assert_false (meta_tree_has_path (tree, "/a/b/c"));
  g_assert_false (meta_tree_has_path (tree, "/a"));

  /* Set a key in journal (not flushed yet) */
  g_assert_true (meta_tree_set_string (tree, "/a/b/c", "test-key", "val1"));
  g_assert_true (meta_tree_has_path (tree, "/"));
  g_assert_true (meta_tree_has_path (tree, "/a/b/c"));
  g_assert_true (meta_tree_has_path (tree, "/a/b"));
  g_assert_true (meta_tree_has_path (tree, "/a"));
  g_assert_false (meta_tree_has_path (tree, "/a/b2"));
  g_assert_false (meta_tree_has_path (tree, "/unrelated/path"));

  /* Flush to base metatree file */
  g_assert_true (meta_tree_flush (tree));
  g_assert_true (meta_tree_has_path (tree, "/"));
  g_assert_true (meta_tree_has_path (tree, "/a/b/c"));
  g_assert_true (meta_tree_has_path (tree, "/a/b"));
  g_assert_false (meta_tree_has_path (tree, "/unrelated/path"));

  g_assert_cmpint (g_stat (tree_file, &st_before), ==, 0);

  /* Removing thousands of non-existent paths must be a no-op and not trigger flushes */
  for (i = 0; i < 5000; i++)
    {
      g_autofree char *p = g_strdup_printf ("/.local/share/Trash/expunged/1234/envs/vllm-env/file_%d.pyc", i);
      changed = TRUE;

      g_assert_true (meta_tree_remove (tree, p, &changed));
      g_assert_false (changed);
    }

  g_assert_cmpint (g_stat (tree_file, &st_after), ==, 0);
  /* Tree file inode/mtime must be untouched since no flush was needed */
  g_assert_cmpuint (st_before.st_ino, ==, st_after.st_ino);

  /* Copy /a/b to /dest/sub in journal -> /dest and /dest/sub/c must be found */
  changed = FALSE;
  g_assert_true (meta_tree_copy (tree, "/a/b", "/dest/sub", &changed));
  g_assert_true (changed);
  g_assert_true (meta_tree_has_path (tree, "/dest"));
  g_assert_true (meta_tree_has_path (tree, "/dest/sub"));
  g_assert_true (meta_tree_has_path (tree, "/dest/sub/c"));

  /* Copying an empty source over a non-empty destination is not a no-op:
   * it clears the destination. */
  g_assert_true (meta_tree_set_string (tree, "/x/y", "test-key", "val2"));
  changed = FALSE;
  g_assert_true (meta_tree_copy (tree, "/empty", "/x", &changed));
  g_assert_true (changed);
  g_assert_false (meta_tree_has_path (tree, "/x"));

  /* Copying nothing over nothing is a no-op */
  changed = TRUE;
  g_assert_true (meta_tree_copy (tree, "/empty", "/nowhere", &changed));
  g_assert_false (changed);
  g_assert_false (meta_tree_has_path (tree, "/nowhere"));

  /* Remove /a/b -> both /a/b and /a/b/c disappear, while /dest/sub/c remains */
  changed = FALSE;
  g_assert_true (meta_tree_remove (tree, "/a/b", &changed));
  g_assert_true (changed);
  g_assert_false (meta_tree_has_path (tree, "/a/b"));
  g_assert_false (meta_tree_has_path (tree, "/a/b/c"));
  g_assert_true (meta_tree_has_path (tree, "/dest/sub/c"));

  /* Removing an already removed path reports no change */
  changed = TRUE;
  g_assert_true (meta_tree_remove (tree, "/a/b", &changed));
  g_assert_false (changed);

  /* Removing /dest removes the copied subtree */
  changed = FALSE;
  g_assert_true (meta_tree_remove (tree, "/dest", &changed));
  g_assert_true (changed);
  g_assert_false (meta_tree_has_path (tree, "/dest"));
  g_assert_false (meta_tree_has_path (tree, "/dest/sub/c"));

  /* /x was cleared by copying /empty over it, and the empty /a node is still
   * present in the tree. The pending journal keeps the root conservatively
   * non-empty because of the COPY entry, so check "/" only after a flush. */
  g_assert_false (meta_tree_has_path (tree, "/x"));
  g_assert_true (meta_tree_has_path (tree, "/a"));

  /* Remove the remaining empty /a node so that the flushed tree is empty */
  changed = FALSE;
  g_assert_true (meta_tree_remove (tree, "/a", &changed));
  g_assert_true (changed);
  g_assert_true (meta_tree_flush (tree));

  /* A completely empty flushed tree has no paths, not even "/" */
  g_assert_false (meta_tree_has_path (tree, "/"));
  g_assert_false (meta_tree_has_path (tree, "/a"));
  g_assert_false (meta_tree_has_path (tree, "/a/b"));
  g_assert_false (meta_tree_has_path (tree, "/dest"));
  g_assert_false (meta_tree_has_path (tree, "/x"));

  meta_tree_unref (tree);

  {
    g_autoptr (GDir) dir = g_dir_open (tmpdir, 0, &error);
    const char *name;

    g_assert_no_error (error);
    while ((name = g_dir_read_name (dir)) != NULL)
      {
        g_autofree char *child = g_build_filename (tmpdir, name, NULL);
        g_assert_cmpint (g_remove (child), ==, 0);
      }
  }
  g_assert_cmpint (g_rmdir (tmpdir), ==, 0);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/metatree/has-path-and-noop-remove", test_has_path_and_noop_remove);
  return g_test_run ();
}
