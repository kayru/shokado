// Fields a hit struct returned by the trace intrinsic can have, read from the ray query.
// BTO(text, opcode, scalar, lanes, cols)
#ifndef BTO
#define BTO(...)
#endif

BTO("found",            RQTYPE,             B32, 1, 0)
BTO("t",                RQDISTANCE,         F32, 1, 0)
BTO("barycentrics",     RQBARYCENTRICS,     F32, 2, 0)
BTO("front",            RQFRONTFACE,        B32, 1, 0)
BTO("instance",         RQINSTANCE,         U32, 1, 0)
BTO("instance_id",      RQINSTANCEID,       U32, 1, 0)
BTO("primitive",        RQPRIMITIVE,        U32, 1, 0)
BTO("geometry",         RQGEOMETRY,         U32, 1, 0)
BTO("object_origin",    RQOBJECTORIGIN,     F32, 3, 0)
BTO("object_direction", RQOBJECTDIRECTION,  F32, 3, 0)
BTO("object_to_world",  RQOBJECTTOWORLD,    F32, 3, 4)
BTO("world_to_object",  RQWORLDTOOBJECT,    F32, 3, 4)

#undef BTO
