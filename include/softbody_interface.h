/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 TwistedModding
 *
 * Soft body interface, version 1. INTERFACE.md is the specification. */
#ifndef SOFTBODY_INTERFACE_H
#define SOFTBODY_INTERFACE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "SBI1" as little-endian bytes. */
#define SOFTBODY_MAGIC 0x31494253u
#define SOFTBODY_VERSION 1u

/* Name of the shared block's file mapping; the argument is the process id. */
#define SOFTBODY_MAPPING_FORMAT L"Local\\SoftbodyInterface.%lu"
#define SOFTBODY_MAPPING_SIZE 64u

/* Every offset is zero and every rotation is identity; `vertices` is null. */
#define SOFTBODY_ENTRY_REST 0x1u

/* The w of an identity rotation; components are value / 32767. */
#define SOFTBODY_ROTATION_ONE 32767

typedef struct SoftbodyVertex {
    float offset[3];
    float previous_offset[3];
    int16_t rotation[4];
} SoftbodyVertex;

typedef struct SoftbodyEntry {
    const void* geometry;
    const void* vertex_buffer;
    const SoftbodyVertex* vertices;
    uint32_t vertex_count;
    uint32_t generation;
    uint32_t flags;
    uint32_t reserved;
} SoftbodyEntry;

typedef struct SoftbodyDirectory {
    uint64_t frame;
    const SoftbodyEntry* entries;
    uint32_t count;
    uint32_t registry_version;
} SoftbodyDirectory;

typedef struct SoftbodyShared {
    /* Written by the producer. */
    uint32_t magic;
    uint32_t version;
    const SoftbodyDirectory* volatile directory;
    /* Written by the consumer. */
    uint32_t consumer_version;
    uint32_t reserved0;
    uint64_t consumer_frame;
    uint64_t reserved[4];
} SoftbodyShared;

#if defined(__cplusplus)
static_assert(sizeof(SoftbodyVertex) == 32, "SoftbodyVertex");
static_assert(sizeof(SoftbodyEntry) == 40, "SoftbodyEntry");
static_assert(sizeof(SoftbodyDirectory) == 24, "SoftbodyDirectory");
static_assert(sizeof(SoftbodyShared) == SOFTBODY_MAPPING_SIZE, "SoftbodyShared");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(SoftbodyVertex) == 32, "SoftbodyVertex");
_Static_assert(sizeof(SoftbodyEntry) == 40, "SoftbodyEntry");
_Static_assert(sizeof(SoftbodyDirectory) == 24, "SoftbodyDirectory");
_Static_assert(sizeof(SoftbodyShared) == SOFTBODY_MAPPING_SIZE, "SoftbodyShared");
#endif

#ifdef __cplusplus
}
#endif

#endif
