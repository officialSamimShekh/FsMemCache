PHP_ARG_ENABLE(memfs, whether to enable memfs support,
[  --enable-memfs           Enable memfs shared memory filesystem support])

if test "$PHP_MEMFS" != "no"; then
    PHP_NEW_EXTENSION(memfs, shm_linklist.c, $ext_shared)
fi