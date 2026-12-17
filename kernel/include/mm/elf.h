#ifndef _ELF_H
#define _ELF_H

#include "core/types.h"
#include "mm/vm.h"

/* ============================================================
 * ELF64 Loader
 * Loads RISC-V and LoongArch64 ELF executables into a new
 * address space and prepares them for execution.
 * ============================================================ */

/* ELF magic */
#define ELF_MAGIC   0x464C457FU  /* "\x7fELF" little-endian */

/* ELF class */
#define ELFCLASS32  1
#define ELFCLASS64  2

/* ELF data encoding */
#define ELFDATA2LSB 1   /* Little endian */
#define ELFDATA2MSB 2   /* Big endian */

/* ELF file type */
#define ET_EXEC     2
#define ET_DYN      3

/* ELF machine type */
#define EM_ARM      40
#define EM_X86_64   62
#define EM_RISCV    243
#define EM_LOONGARCH 258
#define EM_AARCH64  183
#define EM_PPC64    21

/* ELF program header type */
#define PT_NULL     0
#define PT_LOAD     1
#define PT_DYNAMIC  2
#define PT_INTERP   3
#define PT_NOTE     4
#define PT_TLS      7
#define PT_PHDR     6
#define PT_GNU_STACK 0x6474e551
#define PT_A20_START_INFO 0x6a20a200

/* ELF segment flags */
#define PF_X  1   /* Execute */
#define PF_W  2   /* Write */
#define PF_R  4   /* Read */

/* ELF64 types */
typedef uint64_t Elf64_Addr;
typedef uint64_t Elf64_Off;
typedef uint16_t Elf64_Half;
typedef uint32_t Elf64_Word;
typedef int32_t  Elf64_Sword;
typedef uint64_t Elf64_Xword;
typedef int64_t  Elf64_Sxword;

typedef uint32_t Elf32_Addr;
typedef uint32_t Elf32_Off;
typedef uint16_t Elf32_Half;
typedef uint32_t Elf32_Word;
typedef int32_t  Elf32_Sword;

typedef struct {
    uint8_t     e_ident[16];
    Elf32_Half  e_type;
    Elf32_Half  e_machine;
    Elf32_Word  e_version;
    Elf32_Addr  e_entry;
    Elf32_Off   e_phoff;
    Elf32_Off   e_shoff;
    Elf32_Word  e_flags;
    Elf32_Half  e_ehsize;
    Elf32_Half  e_phentsize;
    Elf32_Half  e_phnum;
    Elf32_Half  e_shentsize;
    Elf32_Half  e_shnum;
    Elf32_Half  e_shstrndx;
} Elf32_Ehdr;

typedef struct {
    Elf32_Word  p_type;
    Elf32_Off   p_offset;
    Elf32_Addr  p_vaddr;
    Elf32_Addr  p_paddr;
    Elf32_Word  p_filesz;
    Elf32_Word  p_memsz;
    Elf32_Word  p_flags;
    Elf32_Word  p_align;
} Elf32_Phdr;

/* ELF64 header (64 bytes) */
typedef struct {
    uint8_t     e_ident[16];
    Elf64_Half  e_type;
    Elf64_Half  e_machine;
    Elf64_Word  e_version;
    Elf64_Addr  e_entry;        /* entry point virtual address */
    Elf64_Off   e_phoff;        /* program header offset */
    Elf64_Off   e_shoff;        /* section header offset */
    Elf64_Word  e_flags;
    Elf64_Half  e_ehsize;
    Elf64_Half  e_phentsize;
    Elf64_Half  e_phnum;
    Elf64_Half  e_shentsize;
    Elf64_Half  e_shnum;
    Elf64_Half  e_shstrndx;
} Elf64_Ehdr;

/* ELF64 program header entry (56 bytes) */
typedef struct {
    Elf64_Word  p_type;
    Elf64_Word  p_flags;
    Elf64_Off   p_offset;       /* offset in file */
    Elf64_Addr  p_vaddr;        /* virtual address */
    Elf64_Addr  p_paddr;        /* physical address (ignored) */
    Elf64_Xword p_filesz;       /* size in file */
    Elf64_Xword p_memsz;        /* size in memory */
    Elf64_Xword p_align;
} Elf64_Phdr;

typedef struct {
    Elf64_Word  sh_name;
    Elf64_Word  sh_type;
    Elf64_Xword sh_flags;
    Elf64_Addr  sh_addr;
    Elf64_Off   sh_offset;
    Elf64_Xword sh_size;
    Elf64_Word  sh_link;
    Elf64_Word  sh_info;
    Elf64_Xword sh_addralign;
    Elf64_Xword sh_entsize;
} Elf64_Shdr;

/* Dynamic section tags (the subset the loader walks) */
#define DT_NULL      0
#define DT_HASH      4   /* SysV hash table; its [1] word is the symbol count */
#define DT_STRTAB    5
#define DT_SYMTAB    6
#define DT_RELA      7   /* Elf64_Rela array; the tag's value is an address */
#define DT_RELASZ    8   /* byte size of the DT_RELA array */
#define DT_RELAENT   9   /* byte size of one Elf64_Rela entry */
#define DT_SYMENT    11
#define DT_REL       17
#define DT_RELSZ     18
#define DT_RELENT    19
#define DT_PLTREL    20
#define DT_JMPREL    23
#define DT_GNU_HASH  0x6ffffef5

/* Symbol binding, from the high nibble of st_info */
#define STB_GLOBAL   1
#define STB_WEAK     2

typedef struct {
    Elf64_Sxword d_tag;
    uint64_t     d_un;   /* for DT_RELA/DT_JMPREL an address, else a value */
} Elf64_Dyn;

typedef struct {
    Elf64_Addr   r_offset;
    Elf64_Xword  r_info;
    Elf64_Sxword r_addend;
} Elf64_Rela;

typedef struct {
    Elf32_Sword  d_tag;
    Elf32_Word   d_un;
} Elf32_Dyn;

typedef struct {
    Elf32_Addr   r_offset;
    Elf32_Word   r_info;
    Elf32_Sword  r_addend;
} Elf32_Rela;

typedef struct {
    Elf32_Word   st_name;
    uint8_t      st_info;
    uint8_t      st_other;
    Elf32_Half   st_shndx;    /* 0 == SHN_UNDEF */
    Elf32_Addr   st_value;
    Elf32_Word   st_size;
} Elf32_Sym;

typedef struct {
    Elf64_Word   st_name;
    uint8_t      st_info;
    uint8_t      st_other;
    Elf64_Half   st_shndx;    /* 0 == SHN_UNDEF */
    Elf64_Addr   st_value;
    Elf64_Xword  st_size;
} Elf64_Sym;

struct mm_seg;

/* ---- Load result ---- */
typedef struct elf_load_info {
    uintptr_t entry;
    uintptr_t exec_entry;
    vaddr_t   base;
    vaddr_t   end_va;
    vaddr_t   stack_top;
    vaddr_t   brk;
    vaddr_t   phdr_va;
    uint32_t  phnum;
    uint32_t  phentsize;
    vaddr_t   load_addr;
    size_t    load_size;
    pt_root_t *pgdir;
    vaddr_t   tls_va;
    uint64_t  tls_size;
    vaddr_t   tls_tp;
    vaddr_t   interp_base;
    struct mm_seg *mmap;
    int       is_native_abi;
    uint8_t   has_anon_virt;
    /* Borrowed path used as AT_EXECFN on the initial stack; NULL for images
     * loaded from a buffer. */
    const char *path;
    /* Post-exec credentials published through the auxiliary vector.  The
     * loader only lays out the stack; the credential planner owns these
     * values, and putting them here lets the stack builder publish what the
     * Creds phase will actually install instead of a second guess. */
    uint64_t  aux_uid;
    uint64_t  aux_euid;
    uint64_t  aux_gid;
    uint64_t  aux_egid;
    uint64_t  aux_secure;
#ifdef CONFIG_NOMMU
    void     *nommu_allocs[NOMMU_ALLOC_MAX];
    size_t    nommu_alloc_sizes[NOMMU_ALLOC_MAX];
    uint8_t   nommu_alloc_types[NOMMU_ALLOC_MAX];
    int       num_nommu_allocs;
#endif
} elf_load_info_t;

/* ---- API ---- */

/* Load an ELF file from the filesystem (fd) into current process page tables.
 * Returns 0 on success, negative errno on failure.
 * On success, fills *info with entry point and memory layout. */
int elf_load(int fd, const char *path, elf_load_info_t *info);
void elf_load_info_discard(elf_load_info_t *info);

/* Load an ELF from a memory buffer (for embedded init binary) */
int elf_load_from_buf(const void *buf, size_t len, elf_load_info_t *info);

/* Verify ELF header sanity */
int elf_check_header(const Elf64_Ehdr *eh);

/* Which ABI a guest executable is written against.
 *
 * This is a fact about the *file*, read out of its program headers, so it is
 * declared here rather than in the translation channel: the loader is what
 * already answers it (PT_A20_START_INFO sets elf_load_info_t.is_native_abi),
 * and every consumer of that answer should read the same enumeration.
 *
 * Both members are ELF64 for this host's machine, so the architecture alone
 * does not tell them apart -- which is exactly why the translation channel
 * has to key on the pair rather than on e_machine. */
typedef enum {
    ELF_ABI_LINUX  = 0,   /* an ordinary Linux-ABI executable */
    ELF_ABI_NATIVE = 1,   /* carries PT_A20_START_INFO: A20 native ABI */
} elf_abi_t;

/* A foreign guest, identified by the pair the channel is configured on. */
typedef struct {
    uint16_t machine;     /* EM_* */
    uint8_t  abi;         /* elf_abi_t */
} elf_guest_key_t;

/* Peek at an open file and report whether it is a structurally valid
 * 64-bit LE ELF for a machine that is *not* this host's.  Returns 0 and
 * fills *out with its e_machine and its ABI on a hit; returns -ENOEXEC for
 * a native binary, a non-ELF file, or a corrupt/truncated header.
 *
 * The ABI is derived here, not configured: an image carrying
 * PT_A20_START_INFO is a native-ABI program whatever the administrator has
 * provisioned, and one without it is a Linux-ABI program.  Deriving it is
 * what lets the channel treat the two as separate rows of one registry
 * instead of as "foreign" and "not foreign" -- see docs/zh/kernel/exec-xlator/
 * 04-extending.md for why that distinction has to exist before a native-ABI
 * translator exists, not after.
 *
 * Note what this deliberately does not decide: whether that (machine, ABI)
 * pair is actually translatable.  That is a property of the channel's
 * cmdline configuration rather than of the file, and xlator_lookup() owns
 * it.  An unknown e_machine still ends up on the ordinary ENOEXEC path --
 * it just gets there by failing the configuration lookup rather than by
 * being rejected here.  Likewise a foreign *native* image: it is reported
 * here, and refused there, because refusing it here would put a statement
 * about translation policy in the loader.
 *
 * Callers must treat only 0 as "foreign" and fall through to the ordinary
 * ENOEXEC path for everything else. */
int elf_probe_foreign(int fd, elf_guest_key_t *out);

/* Build initial user stack with argc/argv/envp/auxv.
 * vdso_ehdr, when nonzero, is published as AT_SYSINFO_EHDR (mm/vdso.h);
 * the caller must have mapped the vDSO image at that address.
 *
 * out_auxv receives the auxiliary vector that was written, as {type,value}
 * pairs including the terminating {AT_NULL,0}, and out_auxv_n its pair count.
 * The caller keeps that copy in the new mm_struct_t so /proc/<pid>/auxv can
 * replay it; passing NULL for out_auxv skips the copy, for callers that have
 * no mm to publish it into.
 * Returns new sp value. */
vaddr_t elf_setup_stack(vaddr_t stack_top, int argc, char *const argv[],
                        char *const envp[], const elf_load_info_t *info,
                        vaddr_t vdso_ehdr,
                        uintptr_t out_auxv[A20_AUXV_MAX_PAIRS][2],
                        uint32_t *out_auxv_n);

#if defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)
vaddr_t elf_setup_stack_a20(vaddr_t stack_top, int argc, char *const argv[],
                             char *const envp[], const elf_load_info_t *info,
                             uint32_t stdin_h, uint32_t stdout_h,
                             uint32_t stderr_h, uint32_t self_task_h,
                             uint32_t root_h, uint32_t cwd_h,
                             uint32_t inherited_fd_limit,
                             uint32_t registry_h,
                             const void *bootstrap_data, size_t bootstrap_size,
                             uint32_t device_cap);
vaddr_t elf_setup_stack_a20_dynamic(vaddr_t stack_top, int argc,
                                    char *const argv[], char *const envp[],
                                    const elf_load_info_t *info,
                                    uint32_t stdin_h, uint32_t stdout_h,
                                    uint32_t stderr_h, uint32_t self_task_h,
                                    uint32_t root_h, uint32_t cwd_h,
                                    uint32_t inherited_fd_limit,
                                    uint32_t registry_h,
                                    vaddr_t *start_info_out,
                                    const void *bootstrap_data, size_t bootstrap_size);
#endif

/* Native ELF relocation encodings supplied by arch. */
uint32_t arch_elf_relative_reltype(uint16_t machine);
uint32_t arch_elf_absolute_reltype(uint16_t machine, bool elf64);

#ifdef CONFIG_ELF_EXEC_TEST
/* Test-profile only: arm the current task's next exec to fail at `phase`
 * (a commit-phase discriminant Rust marks failable). */
int proc_exec_test_arm(const void *owner, unsigned phase);
#endif

#endif /* _ELF_H */
