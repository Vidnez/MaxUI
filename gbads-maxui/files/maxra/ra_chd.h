#ifndef RA_CHD_H
#define RA_CHD_H
/* the GBA has no discs: the CD reader of MaxUI's minarch (libchdr) is not needed here */
static inline void RA_initCdReader(void) {}
#endif
