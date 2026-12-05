#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "isam.h"

/* File-Scoped Engine State */
long total_ios = 0;

static ISAM_OpenFile  open_files[BF_MAX_OPEN_FILES];
static ISAM_ErrorCode ISAM_errno         = ISAM_OK;
static int            debug_pinned_count = 0;

/* BF Wrappers & I/O / Pin Accounting */

/* Calls BF_GetBlock, increments total_ios and debug_pinned_count on BF_OK. */
static BF_ErrorCode isam_bf_get_block(int fd, int block_num, BF_Block *block) {
    
    if ( block == NULL || fd < 0 || block_num < 0){
        return BF_ERROR;
    }

    BF_ErrorCode return_val = BF_GetBlock(fd, block_num, block);

    if (return_val == BF_OK ){
        total_ios = total_ios + 1;
        debug_pinned_count = debug_pinned_count + 1;
    }

    return return_val;
}

/* Calls BF_AllocateBlock, increments total_ios and debug_pinned_count on BF_OK. */
static BF_ErrorCode isam_bf_allocate_block(int fd, BF_Block *block) {
    if ( block == NULL || fd < 0 ){
        return BF_ERROR;
    }

    BF_ErrorCode return_val = BF_AllocateBlock(fd, block);

    if (return_val == BF_OK ){
        total_ios = total_ios + 1;
        debug_pinned_count = debug_pinned_count + 1;
    }

    return return_val;
}

/* Calls BF_UnpinBlock, decrements debug_pinned_count on BF_OK. */
static BF_ErrorCode isam_bf_unpin_block(BF_Block *block) {
    if ( block == NULL ){
        return BF_ERROR;
    }

    BF_ErrorCode return_val = BF_UnpinBlock(block);

    if (return_val == BF_OK ){
        debug_pinned_count = debug_pinned_count - 1;
    }

    return return_val;
}

/* Open-File Table Helpers */

/* Returns index of first slot with in_use == 0, or -1 if table is full. */
static int find_free_slot(void) {
    for ( int i = 0; i < BF_MAX_OPEN_FILES; i++){
        if ( open_files[i].in_use == 0){
            return i;
        }
    }
    
    return -1;
}

/* Returns pointer to active slot matching fileDesc, or NULL if not found. */
static ISAM_OpenFile *find_slot_by_fd(int fd) {
    
    if ( fd < 0){ return NULL; }

    for ( int i = 0; i < BF_MAX_OPEN_FILES; i++){
        if ( open_files[i].in_use == 1 && open_files[i].fileDesc == fd ){
            return &open_files[i];
        }
    }

    return NULL;
}

/* Returns 1 if any active slot matches filename, 0 otherwise. */
static int is_file_open(const char *filename) {
    if ( filename == NULL ){
        return 0;
    }

    for ( int i = 0; i < BF_MAX_OPEN_FILES; i++){
        if ( open_files[i].in_use == 1){
            if ( strcmp( open_files[i].filename, filename) == 0){
                return 1;
            }
        }
    }
    return 0;
}

/* Attribute Validation Helper (Day 1) */

/* Validates (attrName, attrLen) against the 5 Record attributes:
 *   "id" (4) -> 0, "firstname" (25) -> 1, "lastname" (20) -> 2,
 *   "postcode" (4) -> 3, "city" (20) -> 4.
 * Returns attr_id (0..4) on match, or -1 on invalid name/length. */
static int resolve_attr_id(const char *attrName, int attrLen) {
    if ( attrName == NULL ){
        return -1;
    }

    if ( strcmp(attrName, "id") == 0 && attrLen == 4 ){
        return ISAM_ATTR_ID;
    }

    if ( strcmp(attrName, "firstname") == 0 && attrLen == 25){
        return ISAM_ATTR_FIRSTNAME;
    }

    if ( strcmp(attrName, "lastname") == 0 && attrLen == 20 ){
        return ISAM_ATTR_LASTNAME;
    }

    if ( strcmp(attrName, "postcode") == 0 && attrLen == 4 ){
        return ISAM_ATTR_POSTCODE;
    }

    if ( strcmp(attrName, "city") == 0 && attrLen == 20 ){
        return ISAM_ATTR_CITY;
    }

    return -1;
}

/* Zero-Malloc Block & Entry Codec (Day 1) */

/* Reads the 4-byte int num_entries from byte offset 0 using memcpy. */
static int get_num_entries(const char *block_data) {
    
    return 0;
}

/* Writes the 4-byte int num_entries to byte offset 0 using memcpy. */
static void set_num_entries(char *block_data, int count) {
    /* TODO */
    (void)block_data; (void)count;
}

/* Returns pointer to slot s inside a Level 1 or Level 2 block:
 *   block_data + ISAM_BLOCK_HEADER_SIZE + slot * entry_size */
static char *get_slot_ptr(char *block_data, int slot, int entry_size) {
    /* TODO */
    (void)block_data; (void)slot; (void)entry_size;
    return NULL;
}

/* Extracts the 4-byte int block_id stored at (entry + attr_len) via memcpy. */
static int read_entry_block_id(const char *entry, int attr_len) {
    /* TODO */
    (void)entry; (void)attr_len;
    return -1;
}

/* Writes (key, block_id) into slot without malloc or unaligned casts.
 * For int keys (id, postcode): memcpy 4 bytes.
 * For string keys: memset(dst, 0, attr_len), then strncpy(dst, key, attr_len).
 * Always write block_id at (dst + attr_len) via memcpy. */
static void write_entry(
    char *block_data,
    int slot,
    int attr_id,
    int attr_len,
    const void *key,
    int block_id
) {
    /* TODO */
    (void)block_data; (void)slot; (void)attr_id;
    (void)attr_len; (void)key; (void)block_id;
}

/* Unified Comparators (Day 1) */

/* Compares two raw keys (no block_id).
 * For int keys: memcpy into locals and compare with < / > (never subtract).
 * For string keys: strncmp(..., attr_len).
 * Returns <0, 0, or >0. */
static int compare_keys(
    const void *key_a,
    const void *key_b,
    int attr_id,
    int attr_len
) {
    /* TODO */
    (void)key_a; (void)key_b; (void)attr_id; (void)attr_len;
    return 0;
}

/* Compares two packed (key, block_id) entries directly inside BF buffers.
 * Compares keys first; on equality, breaks ties by block_id ascending. */
static int compare_entries(
    const char *a,
    const char *b,
    int attr_id,
    int attr_len
) {
    /* TODO */
    (void)a; (void)b; (void)attr_id; (void)attr_len;
    return 0;
}

/* ============================================================================
 * 6. Public ISAM API — Stubs for Day 2+ (Partner A) & Queries (Partner B)
 * ========================================================================== */

ISAM_ErrorCode ISAM_CreateIndex(
    const char *fileName,
    const char *attrName,
    const int attrLen
) {
    /* Day 2 */
    (void)fileName; (void)attrName; (void)attrLen;
    ISAM_errno = ISAM_ERROR;
    return ISAM_ERROR;
}

ISAM_ErrorCode ISAM_DestroyIndex(const char *IndexFileName) {
    /* Day 2 */
    (void)IndexFileName;
    ISAM_errno = ISAM_ERROR;
    return ISAM_ERROR;
}

ISAM_ErrorCode ISAM_OpenIndexFile(const char *IndexFileName, int *IndexFileDesc) {
    /* Day 2 */
    (void)IndexFileName; (void)IndexFileDesc;
    ISAM_errno = ISAM_ERROR;
    return ISAM_ERROR;
}

ISAM_ErrorCode ISAM_CloseIndexFile(int IndexFileDesc) {
    /* Day 2 */
    (void)IndexFileDesc;
    ISAM_errno = ISAM_ERROR;
    return ISAM_ERROR;
}

ISAM_ErrorCode ISAM_InsertEntry(
    int IndexFileDesc,
    void *entryValue,
    void *entryBlockID
) {
    /* Day 2 */
    (void)IndexFileDesc; (void)entryValue; (void)entryBlockID;
    ISAM_errno = ISAM_ERROR;
    return ISAM_ERROR;
}

ISAM_ErrorCode ISAM_SortAscending(int IndexFileDesc) {
    /* Days 3-6 */
    (void)IndexFileDesc;
    ISAM_errno = ISAM_ERROR;
    return ISAM_ERROR;
}

ISAM_ErrorCode ISAM_GetNextEntry(
    int IndexFileDesc,
    void *value,
    int operation,
    int *retBlockID
) {
    /* Partner B */
    (void)IndexFileDesc; (void)value; (void)operation; (void)retBlockID;
    ISAM_errno = ISAM_ERROR;
    return ISAM_ERROR;
}

void ISAM_PrintError(char *ErrorString) {
    /* Day 2 */
    (void)ErrorString;
}

void ISAM_Close(void) {
    /* Day 2 */
}