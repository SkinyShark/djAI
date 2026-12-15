/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* the compiler clears arrays with memset; the second-core image has no libc */
void *memset(void *d, int v, unsigned n);
void *memset(void *d, int v, unsigned n)
{
    unsigned char *p = d;
    while (n--) *p++ = (unsigned char)v;
    return d;
}
