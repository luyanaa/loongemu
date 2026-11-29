/*
 * exec/tb-context.h -- the translation-block context surface the compat
 * exec-all.h references (QEMU's include/exec/tb-context.h subset).
 */
#ifndef EXEC_TB_CONTEXT_H
#define EXEC_TB_CONTEXT_H

#include "qemu/osdep.h"

/* Page-membership bookkeeping shared by the TCG runtime. */
typedef struct TBContext TBContext;
struct TBContext {
    void *page_tree;   /* radix tree of tb_page_addr -> TB lists */
    void *jmp_tree;    /* direct-jump fixup table */
    unsigned nb_tbs;
};

#endif /* EXEC_TB_CONTEXT_H */
