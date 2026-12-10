#ifndef CLEVERFX_HWRT_MESH_SHARED_H
#define CLEVERFX_HWRT_MESH_SHARED_H

enum {
    MESH_VERTICES_SLOT = 10,
    MESH_TRIANGLES_SLOT = 11,
    MESH_INSTANCES_SLOT = 12,
    MESH_ARGUMENTS_SLOT = 13,
    MESH_TEXTURE_CAPACITY = 256,
    MESH_INSTANCE = 1,
    MESH_SMOOTH = 2,
    MESH_ROUGH_RED = 4,
    MESH_TRIPLANAR = 8,     // project the maps along X, Y, Z (MeshInfo.texScale: tiles per metre)
    MESH_OBJECT_SPACE = 16, // triplanar in the instance's own space (take bodies), not world space
};

#endif
