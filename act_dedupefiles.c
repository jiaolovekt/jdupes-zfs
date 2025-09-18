/* Deduplication of files with OS-specific copy-on-write mechanisms
 * This file is part of jdupes; see jdupes.c for license information */

#include "jdupes.h"

#ifdef ENABLE_DEDUPE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "act_dedupefiles.h"
#include "libjodycode.h"

#ifdef __linux__
 /* Use built-in static dedupe header if requested */
 #ifdef STATIC_DEDUPE_H
  #include "linux-dedupe-static.h"
 #else
  #include <linux/fs.h>
 #endif /* STATIC_DEDUPE_H */

 /* If the Linux headers are too old, automatically use the static one */
 #ifndef FILE_DEDUPE_RANGE_SAME
  #warning Automatically enabled STATIC_DEDUPE_H due to insufficient header support
  #include "linux-dedupe-static.h"
 #endif /* FILE_DEDUPE_RANGE_SAME */
 #include <sys/ioctl.h>
 #define JDUPES_DEDUPE_SUPPORTED 1
 #define KERNEL_DEDUP_MAX_SIZE 16777216
 /* Error messages */
 static const char s_err_dedupe_notabug[] = "This is not a bug in jdupes; check your file stats/permissions.";
 static const char s_err_dedupe_repeated[] = "This verbose error description will not be repeated.";
#endif /* __linux__ */

#ifdef __APPLE__
 #ifdef NO_HARDLINKS
 #error Hard link support is required for dedupe on macOS but NO_HARDLINKS was set
 #endif
 #include "act_linkfiles.h"
 #define JDUPES_DEDUPE_SUPPORTED 1
#endif

#ifndef JDUPES_DEDUPE_SUPPORTED
#error Dedupe is only supported on Linux and macOS
#endif


/*
strace -f cp --reflink=always oss3.tgz oo.tgz
openat(AT_FDCWD, "oo.tgz", O_RDONLY|O_PATH|O_DIRECTORY) = -1 ENOENT (No such file or directory)
newfstatat(AT_FDCWD, "oss3.tgz", {st_mode=S_IFREG|0644, st_size=6141510325, ...}, 0) = 0
openat(AT_FDCWD, "oss3.tgz", O_RDONLY)  = 3
newfstatat(3, "", {st_mode=S_IFREG|0644, st_size=6141510325, ...}, AT_EMPTY_PATH) = 0
openat(AT_FDCWD, "oo.tgz", O_WRONLY|O_CREAT|O_EXCL, 0644) = 4
ioctl(4, BTRFS_IOC_CLONE or FICLONE, 3) = 0
close(4)                                = 0
close(3)                                = 0
*/
void dedupefiles(file_t * restrict files)
{
#ifdef __linux__
  struct file_dedupe_range *fdr;
  struct file_dedupe_range_info *fdri;
  file_t *curfile, *curfile2, *dupefile;
  int src_fd;
  int err_twentytwo = 0, err_ninetyfive = 0;
  uint64_t total_files = 0;

  LOUD(fprintf(stderr, "\ndedupefiles: %p\n", files);)

  fdr = (struct file_dedupe_range *)calloc(1,
        sizeof(struct file_dedupe_range)
      + sizeof(struct file_dedupe_range_info) + 1);
  fdr->dest_count = 1;
  fdri = &fdr->info[0];
  for (curfile = files; curfile; curfile = curfile->next) {
    /* Skip all files that have no duplicates */
    if (!ISFLAG(curfile->flags, FF_HAS_DUPES)) continue;
    CLEARFLAG(curfile->flags, FF_HAS_DUPES);

    /* For each duplicate list head, handle the duplicates in the list */
    curfile2 = curfile;
    src_fd = open(curfile->d_name, O_RDONLY);
    /* If an open fails, keep going down the dupe list until it is exhausted */
    while (src_fd == -1 && curfile2->duplicates && curfile2->duplicates->duplicates) {
      fprintf(stderr, "dedupe: open failed (skipping): %s\n", curfile2->d_name);
      exit_status = EXIT_FAILURE;
      curfile2 = curfile2->duplicates;
      src_fd = open(curfile2->d_name, O_RDONLY);
    }
    if (src_fd == -1) continue;
    printf("  [SRC] %s\n", curfile2->d_name);

    /* Run dedupe for each set */
    for (dupefile = curfile->duplicates; dupefile; dupefile = dupefile->duplicates) {
      off_t remain;
      int err;

      /* Don't pass hard links to dedupe */
      if (dupefile->device == curfile->device && dupefile->inode == curfile->inode) {
        printf("  -==-> %s\n", dupefile->d_name);
        continue;
      }

      /* Open destination file, skipping any that fail */
      fdri->dest_fd = open(dupefile->d_name, O_RDWR);
      if (fdri->dest_fd == -1) {
        fprintf(stderr, "dedupe: open failed (skipping): %s\n", dupefile->d_name);
        exit_status = EXIT_FAILURE;
        continue;
      }

      /* Dedupe src <--> dest using FICLONE */
      err = ioctl(fdri->dest_fd, FICLONE, src_fd);

      if (err != 0) {
        int saved_errno = errno;
        fprintf(stderr, "dedupe: ioctl(FICLONE) failed for %s -> %s\n", curfile2->d_name, dupefile->d_name);
          exit_status = EXIT_FAILURE;

        if (saved_errno == EINVAL || saved_errno == EOPNOTSUPP || saved_errno == EPERM ) {
          fprintf(stderr, "       Filesystem does not support FICLONE or files are on different filesystems.\n");
          fprintf(stderr, "       %s\n", s_err_dedupe_notabug);
        } else if (saved_errno == EACCES) {
          fprintf(stderr, "       Permission denied. Check file permissions and ownership.\n");
          fprintf(stderr, "       %s\n", s_err_dedupe_notabug);
        } else if (saved_errno == EROFS) {
          fprintf(stderr, "       Filesystem is read-only or destination file is read-only.\n");
          fprintf(stderr, "       %s\n", s_err_dedupe_notabug);
        } else {
          fprintf(stderr, "       Error: %s (%d)\n", strerror(saved_errno), saved_errno);
	      }
      } else {
        /* Dedupe OK; report to the user and add to file count */
        printf("  ====> %s\n", dupefile->d_name);
        total_files++;
      }
      close((int)fdri->dest_fd);
    }
    printf("\n");
    close(src_fd);
    total_files++;
  }

  if (!ISFLAG(flags, F_HIDEPROGRESS)) fprintf(stderr, "Deduplication done (%" PRIuMAX " files processed)\n", total_files);
  free(fdr);
#endif /* __linux__ */

/* On macOS, clonefile() is basically a "hard link" function, so linkfiles will do the work. */
#ifdef __APPLE__
  linkfiles(files, 2, 0);
#endif /* __APPLE__ */
  return;
}
#endif /* ENABLE_DEDUPE */
