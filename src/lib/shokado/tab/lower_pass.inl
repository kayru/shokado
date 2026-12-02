// SKD(name, group)
#ifndef SKD
#define SKD(...)
#endif

SKD(IDOT,         ARITH)   // Integer dot products as a multiply and a sum of the lanes
SKD(POWI,         ARITH)   // Integer powers as square-and-multiply
SKD(CLASSIFY,     ARITH)   // isfinite and isnormal from isnan, isinf, and abs
SKD(REDUCE,       ARITH)   // any and all as a chain over the lanes
SKD(CLAMP,        ARITH)   // clamp as min and max
SKD(SIGN,         ARITH)   // sign of floats as comparisons and selects
SKD(ISIGN,        ARITH)   // sign of integers as comparisons and selects
SKD(IABS,         ARITH)   // abs of integers as the max of the value and its negation
SKD(POW,          ARITH)   // pow as exp2 of log2
SKD(EXP,          ARITH)   // exp as exp2
SKD(LOG,          ARITH)   // log as log2 with a constant
SKD(ATAN2,        ARITH)   // atan2 as atan of the quotient and a select for each quadrant
SKD(HYPERBOLIC,   ARITH)   // asinh, acosh, and atanh as logarithms
SKD(LDEXP,        ARITH)   // ldexp as a product with exp2 of the exponent
SKD(LENGTH,       ARITH)   // length as the square root of a dot product
SKD(NORMALIZE,    ARITH)   // normalize as a product with the reciprocal square root of a dot product
SKD(CROSS,        ARITH)   // Cross products as shuffles, products, and a difference
SKD(SMOOTHSTEP,   ARITH)   // smoothstep as min, max, and a polynomial
SKD(REFLECT,      ARITH)   // reflect as a dot product, products, and a difference
SKD(DISTANCE,     ARITH)   // distance as the length of a difference
SKD(FACEFORWARD,  ARITH)   // faceforward as a dot product, a comparison, and a select
SKD(REFRACT,      ARITH)   // refract as a dot product, products, a square root, and a select
SKD(DETERMINANT,  ARITH)   // Determinants as cofactor expansions along the first vector
SKD(INVERSE,      ARITH)   // Inverses as the adjugate times the reciprocal of the determinant
SKD(MIX,          ARITH)   // mix as a difference, a product, and a sum
SKD(STEP,         ARITH)   // step as a comparison and a select
SKD(IREM,         ARITH)   // Signed remainders as a quotient, a product, and a difference
SKD(FREM,         ARITH)   // Float remainders as a truncated quotient, a product, and a difference
SKD(ANGLES,       ARITH)   // radians and degrees as products with a constant
SKD(SATURATE,     ARITH)   // saturate as a clamp to 0 and 1
SKD(DECIMAL,      ARITH)   // log10 and exp10 as log2 and exp2 with a constant
SKD(PI,           ARITH)   // sinpi, cospi, and tanpi as products with pi
SKD(SINCOS,       ARITH)   // sincos as a sin and a cos
SKD(NEXTAFTER,    ARITH)   // nextafter as integer steps on the bits
SKD(ILOGB,        ARITH)   // ilogb from the exponent field, or from leading zeros of a subnormal
SKD(MODF,         ARITH)   // modf as a truncation and a difference that keeps the sign of x
SKD(FREXP,        ARITH)   // frexp as ilogb and ldexp
SKD(TRINARY,      ARITH)   // min3, max3, and median3 as chains of min and max
SKD(NANS,         ARITH)   // Float min3, max3, and median3 as chains outside nonans blocks, where AMD_shader_trinary_minmax leaves NaN undefined
SKD(NARROW,       ARITH)   // Saturating, absdiff, and halving ops at 8 bits and min3, max3, and median3 below 32, which GLSL extensions lack
SKD(WIDTHS,       ARITH)   // 8- and 16-bit bit counts, reversals, and bit fields through 32 bits, and 64-bit bit fields as shifts and masks
SKD(ZEROS,        ARITH)   // 8- and 16-bit leading and trailing zero counts through 32 bits
SKD(LEADING,      ARITH)   // 32-bit leading zero counts from findMSB
SKD(LEADING64,    ARITH)   // 64-bit leading zero counts from findMSB
SKD(TRAILING,     ARITH)   // 32-bit trailing zero counts from findLSB and a select
SKD(TRAILING64,   ARITH)   // 64-bit trailing zero counts from findLSB and a select
SKD(UNSIGNED,     ARITH)   // Carries, borrows, and zero counts of signed lanes on unsigned ones
SKD(REVERSED,     ARITH)   // Leading zero counts as the trailing zero counts of the bit reverse
SKD(FINDLSB,      ARITH)   // findLSB from trailing zero counts and a select
SKD(FINDMSB,      ARITH)   // findMSB from leading zero counts
SKD(ROTATE,       ARITH)   // Rotates as two shifts and an or
SKD(SATURATING,   ARITH)   // Saturating adds and subtracts as wrapping ones and selects
SKD(MADSAT,       ARITH)   // Saturating multiply-adds from extended multiplies and carries
SKD(ABSDIFF,      ARITH)   // absdiff as max minus min
SKD(HALVING,      ARITH)   // hadd and rhadd as ands, ors, xors, and a shift
SKD(MULHI,        ARITH)   // mulhi and madhi from the high half of an extended multiply
SKD(MUL24,        ARITH)   // mul24 and mad24 as plain multiplies
SKD(MAD,          ARITH)   // Integer multiply-adds as a multiply and an add
SKD(FINENESS,     ARITH)   // Fine and coarse derivatives as plain ones
SKD(FWIDTH,       ARITH)   // fwidth as the sum of the absolute derivatives
SKD(NORMS,        ARITH)   // 4x8 and 2x16 normalized packing as clamps, scales, shifts, and masks
SKD(PACKS,        ARITH)   // Unsigned 10a2 and 565 packing like the 2x16 ones, and sRGB through unorm4x8
SKD(SNORMS,       ARITH)   // Signed 10a2 packing like the 2x16 ones
SKD(PACK8,        ARITH)   // 8-bit packing and unpacking as clamps, shifts, and masks
SKD(HALF,         ARITH)   // Single half conversions through packHalf2x16 and unpackHalf2x16
SKD(HALFBITS,     ARITH)   // Half conversions as float conversions and bit casts
SKD(HALVES,       ARITH)   // packHalf2x16 and unpackHalf2x16 as single half conversions
SKD(DOTS,         ARITH)   // Packed byte dot products as idot of unpacked lanes and an add
SKD(HALFDOT,      ARITH)   // Half dot products accumulated in floats as conversions, a dot, and an add
SKD(MSAD,         ARITH)   // msad as masked absdiff of unpacked lanes and a sum
SKD(NURI,         ARITH)   // Non-uniform resource indices as the index, on targets that mark none
SKD(ATOMICLOAD,   ATOMIC)  // Atomic loads as atomic ors of zero, or atomic adds of -0.0 on floats
SKD(ATOMICSTORE,  ATOMIC)  // Atomic stores as atomic exchanges
SKD(ATOMICSUB,    ATOMIC)  // Atomic subtractions as atomic adds of the negated value
SKD(SIMDROTATE,   SIMD)    // Simdgroup rotations as shuffles from the lane the rotation reads
SKD(SIMDSHUFFLES, SIMD)    // Shuffles by xor, up, and down as shuffles from the lane they read
SKD(SIMDBALLOTS,  SIMD)    // Ballot bits, inverse ballots, and the lowest and highest set lanes from the words of the ballot
SKD(SIMDCOUNTS,   SIMD)    // Ballot counts of values not made by a ballot in the same block as bit counts of the words
SKD(SIMDPREFIX,   SIMD)    // Inclusive sums, products, and ballot counts as exclusive ones combined with the value of the lane
SKD(SIMDLOGICAL,  SIMD)    // Simdgroup ands, ors, and xors of bools as counts of a ballot
SKD(SIMDCLUSTERS, SIMD)    // Clustered simdgroup operations as a loop of shuffles over the lanes
SKD(SIMDSCANS,    SIMD)    // Inclusive and exclusive minimums, maximums, ands, ors, and xors as a loop of shuffles over the lanes
SKD(SIMDWIDE,     SIMD)    // Sums, products, minimums, and maximums of 64-bit integers as a loop of shuffles over the lanes
SKD(SIMDEQUAL,    SIMD)    // All-equal votes as an all vote of a comparison with the value of the first active lane
SKD(SIMDMASKS,    SIMD)    // Lane masks as the bits below the lane, the lane after it, or the size
SKD(SPILL,        SPILL)   // Arrays and matrices indexed at run time through a local
SKD(SPLIT,        SPLIT)   // Memory holding structs or arrays of arrays as one array per leaf
SKD(COLUMNS,      COLUMNS) // Matrix arithmetic and conversions as one vector operation per column
SKD(PRODUCTS,     COLUMNS) // Matrix products, transposes, and scalings as vector operations
SKD(HEAPS,        HEAPS)   // Heap structs as arithmetic on their starting slot and slots converted to handles
SKD(LAYERS,       LAYERS)  // Single layers as one more coordinate lane of the layered image
SKD(CUBES,        CUBES)   // Cube images as 2D images with a layer per face
SKD(DEMOTE,       DEMOTE)  // demote as a flag, guarded writes, and a kill at the end of the entry point
SKD(KILL,         KILL)    // kill as a demote and returns back through every caller
SKD(RANGES,       RANGES)  // member and rank as comparisons, masks, and searches of tables
SKD(BASEVERTEX,   INPUTS)  // Vertex indices counted from the base vertex of the draw
SKD(BASEINSTANCE, INPUTS)  // Instance indices counted from the base instance of the draw
SKD(POINTCOORD,   INPUTS)  // Point coordinates as the center of the single pixel a point covers
SKD(ZEROSIZE,     INPUTS)  // Values of structs with no data erased, with the parameters that pass them

#undef SKD
