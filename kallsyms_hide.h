/*
 * kallsyms self-hiding: /proc/kallsyms lists every symbol of a live module,
 * and a game-side anti-cheat can simply grep the file for the module prefix.
 * We register a kprobe on kallsyms_show() and swap entries whose name starts
 * with "dfm_" for a benign static entry, so the module's own symbols never
 * reach userspace. Only symbol names are rewritten; nothing else changes.
 */
#ifndef DFM_KALLSYMS_HIDE_H
#define DFM_KALLSYMS_HIDE_H

int dfm_kallsyms_hide_init(void);
void dfm_kallsyms_hide_exit(void);

#endif /* DFM_KALLSYMS_HIDE_H */
