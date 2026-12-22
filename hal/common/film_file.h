/* The file of a film under way. It is written in a folder made for it alone, beside the target, and takes the
 * target's place once it is whole. Nothing here can remove what it did not make: mkdtemp takes a fresh name, unlink
 * no directory, rmdir only an empty one, and rename puts no file over a directory. */
#pragma once
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
typedef struct { char target[PATH_MAX], dir[PATH_MAX], file[PATH_MAX]; } FilmFile;

/* Why a film may not take the name `path`; NULL when nothing is there, or an ordinary file its owner may write. */
static inline const char *film_refusal(const char *path) {
  struct stat s;
  if (lstat(path, &s)) return errno == ENOENT ? NULL : strerror(errno);
  if (S_ISDIR(s.st_mode)) return "it is a directory";
  if (S_ISLNK(s.st_mode)) return "it is a symbolic link";
  if (!S_ISREG(s.st_mode)) return "it is not an ordinary file";
  return access(path, W_OK) ? "it is write-protected" : NULL;
}
/* Makes the folder and names the file in it, f->file, where nothing is. Returns NULL, or why it could not. */
static inline const char *film_open(FilmFile *f, const char *target) {
  const char *why = film_refusal(target), *slash = strrchr(target, '/'), *name = slash ? slash + 1 : target;
  if (why) return why;
  if (!*name) return "it names no file";
  int dir = slash ? (int)(name - target) : 2;
  if (snprintf(f->target, sizeof f->target, "%s", target) >= (int)sizeof f->target ||
      snprintf(f->file, sizeof f->file, "%.*s.cleverfx-XXXXXX/%s", dir, slash ? target : "./", name) >= (int)sizeof f->file)
    return "its path is too long";
  snprintf(f->dir, sizeof f->dir, "%.*s.cleverfx-XXXXXX", dir, slash ? target : "./");
  if (!mkdtemp(f->dir)) return strerror(errno);
  memcpy(f->file, f->dir, strlen(f->dir));
  return NULL;
}
/* Puts a whole film in its place, or drops a broken one. Returns NULL, or why the target was left as it is. */
static inline const char *film_close(FilmFile *f, bool whole) {
  const char *why = whole ? film_refusal(f->target) : NULL;
  if (whole && !why && rename(f->file, f->target)) why = strerror(errno);
  unlink(f->file);
  DIR *own = rmdir(f->dir) ? opendir(f->dir) : NULL; /* an encoder that failed may leave its scratch file */
  for (struct dirent *e; own && (e = readdir(own));)
    if (e->d_type != DT_DIR) unlinkat(dirfd(own), e->d_name, 0);
  if (own) closedir(own), rmdir(f->dir);
  return why;
}
