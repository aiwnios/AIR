/* Keep the pilot separate from C option parsing: only a leading HolyC
 * selector can claim argv. In particular a C option value cannot route to a
 * different frontend just because it happens to contain one of these flags. */
#ifdef AIRCC_HOLYC_EXECUTABLE
#include "../include/air/holyc_batch.h"

static struct stat check_paired_runtime(void) {
    const char *self=realpath("/proc/self/exe",NULL);
    const char *paired=realpath(AIRCC_HOLYC_DRIVER,NULL);
    if (!self || !eq(self,paired))
        error("companion dispatch requires the original composed build-tree aircc",NULL);

    struct stat runtime;
    if (stat(AIRCC_HOLYC_EXECUTABLE,&runtime) || !S_ISREG(runtime.st_mode) ||
        access(AIRCC_HOLYC_EXECUTABLE,X_OK))
        error("missing executable HolyC companion; rebuild target aircc",AIRCC_HOLYC_EXECUTABLE);
    return runtime;
}

#endif

static void dispatch_holyc(const Args *a) {
    if (!a->n) return;
    bool standard=eq(a->v[0],"-std=holyc"), jit=eq(a->v[0],"--jit");
    if (!standard&&!jit) return;
    if (a->n<2 || !eq(a->v[1],standard?"--jit":"-std=holyc"))
        error("HolyC requires leading -std=holyc --jit",NULL);
    bool abi=false, classic_bridge=false, tls=false;
#ifdef AIRCC_HOLYC_REGVA
    bool regva=false;
#endif
    size_t i=2;
    for (;i<a->n;++i) {
        const char *s=a->v[i];
        if (prefix(s,"-mabi=")) {
            if (abi) error("HolyC JIT expects only one ABI selection",s);
            abi=true;
            if (eq(s+6,"templeos-bridge")) classic_bridge=true;
#ifdef AIRCC_HOLYC_REGVA
            else if (eq(s+6,"aiwn-sysv")) regva=true;
#else
            else if (eq(s+6,"aiwn-sysv"))
                error("aiwn-sysv requires the in-tree paired Linux x86-64 build with AIWN_EXPERIMENTAL_TIER_LIFECYCLE=ON",s);
#endif
            else if (!eq(s+6,"native") && !eq(s+6,"legacy-aiwn"))
                error("unsupported HolyC JIT ABI; see the modes listed by --help",s);
        } else if (prefix(s,"-mholytls-model=")) {
            if (tls) error("HolyC JIT expects only one TLS model selection",s);
            tls=true;
            if (!eq(s,"-mholytls-model=hosted"))
                error("unsupported HolyC JIT TLS model; only hosted is available",s);
        } else break;
    }
    if (a->n-i!=1 || !a->v[i][0] || a->v[i][0]=='-')
        error("HolyC JIT expects exactly one .HC source and no C compiler options",NULL);
#ifndef AIRCC_HOLYC_CLASSIC_ABI
    if (classic_bridge)
        error("TempleOS call bridge requires the in-tree paired Linux x86-64 build",NULL);
#endif
#ifndef AIRCC_HOLYC_EXECUTABLE
    error("HolyC JIT is not enabled in this aircc build",NULL);
#else
    const char *source=a->v[i];
    struct stat runtime=check_paired_runtime(), image, input;
    const char *drive=realpath(AIRCC_HOLYC_BOOT_DIR,NULL);
    if (!drive || stat(joinpath(drive,"HCRT2.BIN"),&image) || !S_ISREG(image.st_mode) ||
        image.st_size<=0)
        error("missing paired HolyC boot files; rebuild target aircc",AIRCC_HOLYC_BOOT_DIR);
    if (image.st_mtim.tv_sec<runtime.st_mtim.tv_sec ||
        (image.st_mtim.tv_sec==runtime.st_mtim.tv_sec && image.st_mtim.tv_nsec<runtime.st_mtim.tv_nsec))
        error("HolyC boot image is older than its companion; rebuild target aircc",drive);

    const char *file=realpath(source,NULL);
    if (!file || stat(file,&input) || !S_ISREG(input.st_mode) || access(file,R_OK))
        error("cannot read HolyC source",source);
    const char *leaf=basename_of(file);
    if (!air_holyc_batch_source_suffix(leaf))
        error("HolyC JIT expects a .HC source",source);
    if (strlen(file)>=AIR_HOLYC_BATCH_PATH_LIMIT)
        error("HolyC source exceeds the boot VFS path limit",source);

    size_t root=strlen(drive);
    bool inside=!strncmp(file,drive,root) && file[root]=='/';
    const char *entry=inside ? file+root+1 : leaf;
    if (!air_holyc_batch_include(entry,inside))
        error("unsupported character in HolyC source path",NULL);
    const char *project=NULL;
    if (!inside) {
        size_t directory_len=(size_t)(leaf-file)-1;
        project=strndup(file,directory_len ? directory_len : 1);
        if (!project) error("cannot select HolyC project directory",strerror(errno));
    }

    /* The strict runtime mounts an external source's parent on its own
     * per-process drive. Pass parent and entry separately: only the
     * already validated entry string goes into the HolyC #include. */
    if (unsetenv("AIWN_BOOT_OVERRIDE"))
        error("cannot select paired HolyC boot image",strerror(errno));
    /* Keep native/legacy-aiwn and hosted TLS as validated compatibility
     * spellings: the companion currently selects its own ABI and has no TLS
     * flag, so only templeos-bridge and aiwn-sysv change its argv. */
    const char *cmd[9]={AIRCC_HOLYC_EXECUTABLE,"-t",drive,"-dFc","--" AIR_HOLYC_BATCH_FLAG};
    size_t ncmd=5;
#ifdef AIRCC_HOLYC_CLASSIC_ABI
    if (classic_bridge) cmd[ncmd++]="--" AIR_HOLYC_CLASSIC_BRIDGE_FLAG;
#endif
#ifdef AIRCC_HOLYC_REGVA
    if (regva) cmd[ncmd++]="--" AIR_HOLYC_REGVA_FLAG;
#endif
    if (project) cmd[ncmd++]=cat("--" AIR_HOLYC_PROJECT_FLAG "=",project);
    cmd[ncmd++]=cat(inside ? "T:/" : AIR_HOLYC_PROJECT_PREFIX,entry);
    cmd[ncmd]=NULL;
    /* Exec the pinned companion directly. No shell, PATH, temporary boot
     * tree, or process-status reconstruction. */
    execv(cmd[0],(char *const *)cmd);
    error("cannot run HolyC companion",strerror(errno));
#endif
}
