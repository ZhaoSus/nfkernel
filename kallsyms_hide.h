/*
 * procfs self-hiding: filter this module's records from /proc/kallsyms and
 * /proc/modules without keeping references in open seq_files.
 */
#ifndef DFM_KALLSYMS_HIDE_H
#define DFM_KALLSYMS_HIDE_H

int dfm_kallsyms_hide_init(void);
void dfm_kallsyms_hide_exit(void);

#endif /* DFM_KALLSYMS_HIDE_H */
