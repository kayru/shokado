// Functions the compiler answers or expands itself, named by [[intrinsic(n)]] on a body-less
// function. The constant ones are const fns.
// SKD(name, text, constant)
#ifndef SKD
#define SKD(...)
#endif

SKD(NONE,     "none",     0)
SKD(SIZE_OF,  "size_of",  1) // Bytes a type takes in storage memory
SKD(ALIGN_OF, "align_of", 1) // Alignment of a type in storage memory
SKD(COUNT_OF, "count_of", 1) // Elements an index reaches: lanes, columns, array elements, table entries
SKD(TRACE,    "trace",    0) // Ray query loop calling the [[any_hit]] function of the module on candidates

#undef SKD
