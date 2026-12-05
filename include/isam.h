#ifndef ISAM_H
#define ISAM_H

#include "bf.h"

/* Mandatory Sort Buffer Cap */
#ifndef ISAM_BUFFERS_FOR_SORTING
#define ISAM_BUFFERS_FOR_SORTING 50
#endif

/* 
 * On-Disk Format Constants
 *
 * File layout for <fileName>-<attrName>.isam (BF_BLOCK_SIZE = 512 bytes):
 *   Block 0                : ISAM_info metadata struct
 *   Blocks 1 .. L1         : Level 1 (leaf) blocks
 *   Blocks L1+1 .. L1+L2   : Level 2 (sparse directory) blocks
 *
 * Level 1 & Level 2 block layout (identical 512-byte structure):
 *   [0 .. 3]               : int num_entries
 *   [4 + s * entry_size]   : slot s = (key[attr_len], int block_id)
 *                            NOTE: entry_size is not always 4-byte aligned
 *                            (e.g., 29B for firstname). Always use memcpy().
 */
#define ISAM_MAGIC             "ISAM2026"
#define ISAM_MAGIC_LEN         16
#define ISAM_ATTR_NAME_LEN     16
#define ISAM_MAX_KEY_LEN       25   /* Largest attribute: firstname[25] */
#define ISAM_MAX_FILENAME      256
#define ISAM_BLOCK_HEADER_SIZE ((int)sizeof(int))

/* Attribute IDs (match CLI -a flag: 0..4) */
#define ISAM_ATTR_ID           0    /* int      (4 bytes)  */
#define ISAM_ATTR_FIRSTNAME    1    /* char[25] (25 bytes) */
#define ISAM_ATTR_LASTNAME     2    /* char[20] (20 bytes) */
#define ISAM_ATTR_POSTCODE     3    /* int      (4 bytes)  */
#define ISAM_ATTR_CITY         4    /* char[20] (20 bytes) */

/* Comparison Operators for ISAM_GetNextEntry & CLI -o flag */
#ifndef EQUAL
#define EQUAL                  1
#endif
#ifndef LESS_THAN
#define LESS_THAN              2
#endif
#ifndef GREATER_THAN
#define GREATER_THAN           3
#endif

/* Error Codes */
typedef enum ISAM_ErrorCode {
    ISAM_OK,
    ISAM_ERROR,
    ISAM_EOVAL,
    ISAM_EOF
} ISAM_ErrorCode;

/* Block 0 On-Disk Metadata */
typedef struct ISAM_info {
    char magic[ISAM_MAGIC_LEN];         /* "ISAM2026" file signature         */
    char attr_name[ISAM_ATTR_NAME_LEN]; /* e.g., "id", "firstname", "city"   */
    int  attr_id;                       /* 0..4                              */
    int  attr_len;                      /* 4, 25, 20, 4, or 20               */
    int  entry_size;                    /* attr_len + (int)sizeof(int)       */
    int  max_entries_per_block;         /* (512 - 4) / entry_size            */
    int  level1_blocks;                 /* Number of L1 blocks (1..L1)       */
    int  level2_start_block;            /* L1 + 1 once sorted, else 0        */
    int  level2_blocks;                 /* Number of L2 blocks once sorted   */
    int  is_sorted;                     /* 0 = unsorted, 1 = sorted + L2 ok  */
    long total_entries;                 /* Total leaf entries inserted       */
} ISAM_info;

_Static_assert(sizeof(ISAM_info) <= BF_BLOCK_SIZE,
               "ISAM_info must fit inside a single 512-byte BF block");

/* In-Memory Runtime State (stored in isam.c open-file table, never on disk) */
typedef struct ISAM_Iterator {
    int  active;                        /* 0 = idle / reset, 1 = scanning    */
    int  last_op;                       /* Previous operation (1, 2, or 3)   */
    char last_value[ISAM_MAX_KEY_LEN];  /* Raw key bytes of previous query   */
    int  current_block;                 /* Current L1 block ID (1..L1)       */
    int  current_slot;                  /* Next slot index to read in block  */
} ISAM_Iterator;

typedef struct ISAM_OpenFile {
    int           in_use;
    int           fileDesc;
    char          filename[ISAM_MAX_FILENAME];
    BF_Block     *block0;               /* Pinned Block 0 handle while open  */
    ISAM_info    *info;                 /* Pointer into block0's data buffer */
    int           meta_dirty;           /* 1 if Block 0 needs SetDirty/flush */
    ISAM_Iterator iter;                 /* Scan state for ISAM_GetNextEntry  */
} ISAM_OpenFile;

/* Shared I/O Counter */
extern long total_ios;

/* functions */
ISAM_ErrorCode ISAM_CreateIndex( const char *fileName, const char *attrName, const int attrLen );

ISAM_ErrorCode ISAM_DestroyIndex( const char *IndexFileName );

ISAM_ErrorCode ISAM_OpenIndexFile( const char *IndexFileName, int *IndexFileDesc );

ISAM_ErrorCode ISAM_CloseIndexFile( int IndexFileDesc );

ISAM_ErrorCode ISAM_InsertEntry( int IndexFileDesc, void *entryValue, void *entryBlockID );

ISAM_ErrorCode ISAM_SortAscending( int IndexFileDesc );

ISAM_ErrorCode ISAM_GetNextEntry( int IndexFileDesc, void *value, int operation, int *retBlockI );

void ISAM_PrintError( char *ErrorString );

void ISAM_Close(void);

#endif /* ISAM_H */