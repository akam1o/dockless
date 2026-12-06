// Loading ELF executables (and their interpreter) into an address space, and the initial stack.
#include "vm.h"

static int load_elf(mm_t *m, const char *host, uint64_t want_base, image_t *im, char *interp, size_t ilen);
static int setup_depth(mm_t *m, const char *path, char **argv, char **envp, uint64_t *entry, uint64_t *sp_out, int depth);

static int load_elf(mm_t *m, const char *host, uint64_t want_base, image_t *im, char *interp, size_t ilen) {
  int fd = open(host, O_RDONLY | O_NOFOLLOW_ANY);  // (resolved: see sys/path.c's NFA)
  if (fd < 0) return -sys_lerr(errno);
  ehdr_t eh; phdr_t ph[64];
  if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, "\177ELF", 4) || eh.e_machine != 183 ||
      !eh.e_phnum || eh.e_phnum > 64 || eh.e_phentsize != sizeof *ph ||
      pread(fd, ph, eh.e_phnum * sizeof *ph, eh.e_phoff) != (ssize_t)(eh.e_phnum * sizeof *ph)) { close(fd); return -ENOEXEC; }
  uint64_t lo = ~0ull, hi = 0, phdr = 0;
  if (interp) interp[0] = 0;
  for (int i = 0; i < eh.e_phnum; i++) {
    if (ph[i].p_type == 1) {
      if (ph[i].p_filesz > ph[i].p_memsz || ph[i].p_vaddr + ph[i].p_memsz < ph[i].p_vaddr || ph[i].p_vaddr + ph[i].p_memsz > VA_SIZE) { close(fd); return -ENOEXEC; }
      if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
      if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
    } else if (ph[i].p_type == 3 && interp) {
      size_t n = ph[i].p_filesz < ilen ? ph[i].p_filesz : ilen - 1;
      if (pread(fd, interp, n, ph[i].p_offset) != (ssize_t)n) { close(fd); return -ENOEXEC; }
      interp[n] = 0;
    } else if (ph[i].p_type == 6) phdr = ph[i].p_vaddr;
  }
  if (hi <= lo) { close(fd); return -ENOEXEC; }
  if (eh.e_type == 3 && !want_base) want_base = vma_gap(m, PG_ROUND(hi) - PG_TRUNC(lo));
  uint64_t bias = eh.e_type == 3 ? want_base - PG_TRUNC(lo) : 0;
  for (int i = 0; i < eh.e_phnum; i++) {
    if (ph[i].p_type != 1) continue;
    int prot = (ph[i].p_flags & 4 ? PROT_READ : 0) | (ph[i].p_flags & 2 ? PROT_WRITE : 0) | (ph[i].p_flags & 1 ? PROT_EXEC : 0);
    uint64_t start = PG_TRUNC(ph[i].p_vaddr + bias), end = PG_ROUND(ph[i].p_vaddr + bias + ph[i].p_memsz);
    uint64_t lead = (ph[i].p_vaddr + bias) - start;
    vma_add(m, start, end, prot, MAP_PRIVATE, fd, ph[i].p_offset - lead, ph[i].p_filesz + lead);
  }
  close(fd);
  if (!phdr)
    for (int i = 0; i < eh.e_phnum; i++)
      if (ph[i].p_type == 1 && eh.e_phoff >= ph[i].p_offset && eh.e_phoff < ph[i].p_offset + ph[i].p_filesz)
        phdr = ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
  im->bias = bias; im->entry = eh.e_entry + bias; im->phdr = phdr + bias; im->phnum = eh.e_phnum;
  uint64_t end = PG_ROUND(hi + bias);
  if (end > m->brk_base) m->brk_base = end;
  return 0;
}

static int setup_depth(mm_t *m, const char *path, char **argv, char **envp, uint64_t *entry, uint64_t *sp_out, int depth) {
  char host[4096], interp[512], ihost[4096];
  int r = sys_resolve(path, host, 1);
  if (r) return r;
  struct stat st;
  if (fstatat(AT_FDCWD, host, &st, AT_SYMLINK_NOFOLLOW_ANY)) return -ENOENT;
  if (!S_ISREG(st.st_mode) || !(st.st_mode & 0111)) return -EACCES;
  // a script: its interpreter, with the script's path in front of the arguments
  char head[256] = {0};
  int fd = open(host, O_RDONLY | O_NOFOLLOW_ANY);
  if (fd < 0) return -sys_lerr(errno);
  ssize_t hn = read(fd, head, sizeof head - 1);
  close(fd);
  if (hn > 2 && head[0] == '#' && head[1] == '!') {
    if (depth >= 4) return -40;
    char *e = strchr(head, '\n'); if (e) *e = 0;
    char *ip = head + 2; while (*ip == ' ' || *ip == '\t') ip++;
    char *arg = ip; while (*arg && *arg != ' ' && *arg != '\t') arg++;
    if (*arg) { *arg++ = 0; while (*arg == ' ' || *arg == '\t') arg++; }
    int argc = 0;
    while (argv[argc]) argc++;
    char **nv = calloc(argc + 4, sizeof *nv);
    int k = 0;
    nv[k++] = ip;
    if (*arg) nv[k++] = arg;
    nv[k++] = (char *)path;
    for (int i = 1; i < argc; i++) nv[k++] = argv[i];
    r = setup_depth(m, ip, nv, envp, entry, sp_out, depth + 1);
    free(nv);
    return r;
  }
  image_t exe, ld = {0};
  vma_add(m, STACK_TOP - STACK_SIZE, STACK_TOP, PROT_READ | PROT_WRITE, MAP_PRIVATE, -1, 0, 0);
  vma_add(m, TRAMP_VA, TRAMP_VA + PG, PROT_READ | PROT_EXEC, MAP_PRIVATE, -1, 0, 0);
  vma_find(m, TRAMP_VA)->tramp = 1;
  if ((r = load_elf(m, host, 0xAAAAAAAA0000ull, &exe, interp, sizeof interp))) return r;
  *entry = exe.entry;
  if (interp[0]) {
    if ((r = sys_resolve(interp, ihost, 1))) return r;
    if ((r = load_elf(m, ihost, 0, &ld, NULL, 0))) return r;
    *entry = ld.entry;
  }
  m->brk_base = m->brk_cur = PG_ROUND(m->brk_base) + 0x100000;
  // strings, then argv, envp and auxv, written through m's window after faulting the pages in
  int argc = 0, envc = 0;
  while (argv[argc]) argc++;
  while (envp[envc]) envc++;
  size_t need = strlen(path) + 64 + 16 * 8 * 2 + 256;
  for (int i = 0; i < argc; i++) need += strlen(argv[i]) + 9;
  for (int i = 0; i < envc; i++) need += strlen(envp[i]) + 9;
  if (need > STACK_SIZE / 4) return -E2BIG;
  for (uint64_t va = PG_TRUNC(STACK_TOP - need - 64); va < STACK_TOP; va += PG) if (fault_in(m, va, 1)) return -EFAULT;
  uint64_t sp = STACK_TOP;
#define PUSH(src, n) (sp -= (n), memcpy((void *)WA(m, sp), (src), (n)), sp)
  uint64_t *aptr = calloc(argc + 1, 8), *eptr = calloc(envc + 1, 8);
  uint64_t execfn = PUSH(path, strlen(path) + 1);
  for (int i = envc - 1; i >= 0; i--) eptr[i] = PUSH(envp[i], strlen(envp[i]) + 1);
  for (int i = argc - 1; i >= 0; i--) aptr[i] = PUSH(argv[i], strlen(argv[i]) + 1);
  uint8_t rnd[16]; arc4random_buf(rnd, 16);
  uint64_t rndp = PUSH(rnd, 16);
  uint64_t platform = PUSH("aarch64", 8);
  sp &= ~15ull;
  uint64_t aux[] = {3, exe.phdr, 4, sizeof(phdr_t), 5, (uint64_t)exe.phnum, 6, PG, 7, interp[0] ? ld.bias : 0, 8, 0, 9, exe.entry,
                    11, 0, 12, 0, 13, 0, 14, 0, 15, platform,
                    16, (1 << 0) | (1 << 1) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 6) | (1 << 7) | (1 << 8),
                    17, 100, 23, 0, 25, rndp, 26, 0, 31, execfn, 0, 0};
  size_t words = 1 + (argc + 1) + (envc + 1) + sizeof aux / 8;
  if (words & 1) sp -= 8;
  PUSH(aux, sizeof aux);
  PUSH(eptr, (envc + 1) * 8);
  PUSH(aptr, (argc + 1) * 8);
  uint64_t a = argc;
  PUSH(&a, 8);
#undef PUSH
  free(aptr); free(eptr);
  *sp_out = sp;
  return 0;
}

int setup_process(mm_t *m, const char *path, char **argv, char **envp, uint64_t *entry, uint64_t *sp_out) {
  return setup_depth(m, path, argv, envp, entry, sp_out, 0);
}

uint64_t kernel_root, vectors_pa;
