// SKD(name, text)
#ifndef SKD
#define SKD(...)
#endif

SKD(SCALAR,       "")
SKD(VECTOR,       "vector")
SKD(MATRIX,       "matrix")
SKD(ARRAY,        "array")
SKD(TABLE,        "table")
SKD(ENUM,         "")
SKD(DOMAIN,       "")
SKD(STRUCT,       "")
SKD(SIGNATURE,    "")
SKD(FUNCTION,     "")
SKD(TUPLE,        "")
SKD(REFERENCE,    "")
SKD(IMAGE,        "")
SKD(SAMPLER,      "")
SKD(ACCELERATION, "")
SKD(RAYQUERY,     "")
SKD(SPACE,        "")
SKD(PARAM,        "")
SKD(POISON,       "") // a type that failed to check, absorbing everything made from it
SKD(INFER,        "")

#undef SKD
