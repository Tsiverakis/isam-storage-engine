#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "isam.h"
#include <unistd.h>

/* File-Scoped Engine State */
long total_ios = 0;

static ISAM_OpenFile  open_files[BF_MAX_OPEN_FILES];
static ISAM_ErrorCode ISAM_errno=ISAM_OK;
static int debug_pinned_count=0;


static int is_valid_op(int op){
  return op==EQUAL || op==LESS_THAN || op==GREATER_THAN;
}
static int key_matches_op(const void *key, const void *value, int op, int attr_id, int attr_len);
static int iter_query_changed(const ISAM_Iterator *it, const void *value, int op, int attr_id, int attr_len);
static void iter_save_query(ISAM_Iterator *it, const void *value, int op, int attr_id, int attr_len);
static int find_l1_start_block_sorted(ISAM_OpenFile *slot, const void *value, int strict_less);
static int should_stop_early_sorted(const void *key, const void *value, int op, int attr_id, int attr_len);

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
    
    if ( block_data == NULL){
        return -1;
    }

    int count = 0;
    memcpy(&count, block_data, sizeof(int));
    return count;
}

/* Writes the 4-byte int num_entries to byte offset 0 using memcpy. */
static void set_num_entries(char *block_data, int count) {
    if( block_data ==NULL || count < 0){
        return;
    }

    memcpy(block_data, &count, sizeof(int));
}

/* Returns pointer to slot s inside a Level 1 or Level 2 block:
 *   block_data + ISAM_BLOCK_HEADER_SIZE + slot * entry_size */
static char *get_slot_ptr(char *block_data, int slot, int entry_size) {
    if ( block_data == NULL || slot < 0 || entry_size <= 0){
        return NULL;
    }

    int max_slots = ( BF_BLOCK_SIZE - ISAM_BLOCK_HEADER_SIZE)/ entry_size;
    if (slot >= max_slots){
        return NULL;
    }

    return block_data + ISAM_BLOCK_HEADER_SIZE + (slot * entry_size);
}

/* Extracts the 4-byte int block_id stored at (entry + attr_len) via memcpy. */
static int read_entry_block_id(const char *entry, int attr_len) {
    if ( entry == NULL || attr_len <= 0){
        return -1;
    }

    int block_id = -1;
    memcpy(&block_id, (entry + attr_len), sizeof(int));
    return block_id;
}

/* Writes (key, block_id) into slot without malloc or unaligned casts.
 * For int keys (id, postcode): memcpy 4 bytes.
 * For string keys: memset(dst, 0, attr_len), then strncpy(dst, key, attr_len).
 * Always write block_id at (dst + attr_len) via memcpy. */
static void write_entry( char *block_data, int slot, int attr_id, int attr_len, const void *key, int block_id ) {
    if ( block_data == NULL || key ==NULL || attr_len <=0){
        return;
    }

    int entry_size = attr_len + sizeof(int);
    char *dest = get_slot_ptr(block_data, slot, entry_size);
    if ( dest == NULL){
        return;
    } 

    if ( attr_id == ISAM_ATTR_ID || attr_id == ISAM_ATTR_POSTCODE){
        memcpy(dest, key, sizeof(int));

    }else{
        memset(dest, 0, attr_len);
        strncpy(dest, (const char *)key, attr_len);

    }

    memcpy(dest + attr_len, &block_id, sizeof(int));
}

/* Unified Comparators (Day 1) */

/* Compares two raw keys (no block_id).
 * For int keys: memcpy into locals and compare with < / > (never subtract).
 * For string keys: strncmp(..., attr_len).
 * Returns <0, 0, or >0. */
static int compare_keys( const void *key_a, const void *key_b, int attr_id, int attr_len ) {
    if ( key_a == NULL || key_b == NULL || attr_len <= 0){
        return 0;
    }

    if ( attr_id == ISAM_ATTR_ID || attr_id == ISAM_ATTR_POSTCODE){
        int a = 0, b = 0;
        memcpy( &a, key_a, sizeof(int));
        memcpy( &b, key_b, sizeof(int));

        if ( a < b ){
            return -1;
        }
        if ( a > b ){
            return 1;
        }

        return 0;
    }else{
        return strncmp((const char *)key_a, (const char *)key_b, attr_len);
    }
}

/* Compares two packed (key, block_id) entries directly inside BF buffers.
 * Compares keys first; on equality, breaks ties by block_id ascending. */
static int compare_entries( const char *a, const char *b, int attr_id, int attr_len ) {
    if( a == NULL || b == NULL || attr_len <= 0){
        return 0;
    }

    int compare = compare_keys( a, b, attr_id, attr_len);
    if (compare != 0){
        return compare;
    }

    int bid_a = read_entry_block_id(a, attr_len);
    int bid_b = read_entry_block_id(b, attr_len);

    if ( bid_a < bid_b ){
        return -1;
    }

    if ( bid_a > bid_b){
        return 1;
    }

    return 0;
}



static int key_matches_op(const void *key, const void *value, int op, int attr_id, int attr_len){
    int cmp=compare_keys(key, value, attr_id, attr_len);

    if(op==EQUAL){
        return cmp==0;
    }

    if(op==LESS_THAN){
        return cmp<0;
    }

    if(op==GREATER_THAN){
        return cmp>0;
    }

    return 0;
}


static int iter_query_changed(const ISAM_Iterator *it, const void *value, int op, int attr_id, int attr_len){
    if(!it->active || it->last_op!=op){
        return 1;
    }

    return compare_keys(it->last_value, value, attr_id, attr_len)!=0;
}


static void iter_save_query(ISAM_Iterator *it, const void *value, int op, int attr_id, int attr_len){
    memset(it->last_value, 0, sizeof(it->last_value));

    if(attr_id==ISAM_ATTR_ID || attr_id==ISAM_ATTR_POSTCODE){
        memcpy(it->last_value, value, sizeof(int));
    }else{
        int copy_len=attr_len;

        if(copy_len> (int)sizeof(it->last_value)){
            copy_len= (int)sizeof(it->last_value);
        }

        strncpy(it->last_value, (const char *)value, (size_t)copy_len);
    }
    it->last_op = op;
    it->active = 1;
}


/* Βρίσκει το πρώτο L1 block από το οποίο πρέπει να ξεκινήσει η σάρωση σε sorted index.
 * Αν strict_less == 1 ψάχνει last entry με key < value (για EQUAL).
 * Αν strict_less == 0 ψάχνει last entry με key <= value (για GREATER_THAN). */
static int find_l1_start_block_sorted(ISAM_OpenFile *slot, const void *value, int strict_less){
    ISAM_info *info=slot->info;
    if(info->level1_blocks<=0){
        return 1;
    }
    if(info->level2_blocks<=0 || info->level2_start_block<=0){
        return 1;
    }

    int start_l1_block =1;
    BF_Block *l2_block=NULL;
    BF_Block_Init(&l2_block);
    if(l2_block==NULL){
        return 1;
    }

    for(int b=0; b<info->level2_blocks; b++){
        int l2_id=info->level2_start_block+b;

        if(isam_bf_get_block(slot->fileDesc, l2_id, l2_block)!=BF_OK){
            BF_Block_Destroy(&l2_block);
            return 1;
        }

        char *data=BF_Block_GetData(l2_block);
        int count=get_num_entries(data);

        for(int s=0; s<count; s++){
            char *entry=get_slot_ptr(data, s, info->entry_size);
            
            if(entry==NULL){
                continue;
            }

            int cmp=compare_keys(entry, value, info->attr_id, info->attr_len);
            if((strict_less && cmp<0) || (!strict_less && cmp<=0)){
                int target_l1 = read_entry_block_id(entry, info->attr_len);

                if(target_l1>=1 && target_l1<=info->level1_blocks){
                    start_l1_block=target_l1;
                }
            }else{
                s=count;
                b=info->level2_blocks;
            }           
        }

        isam_bf_unpin_block(l2_block);
    }

    BF_Block_Destroy(&l2_block);
    return start_l1_block;
}


static int should_stop_early_sorted(const void *key, const void *value, int op, int attr_id, int attr_len){
    int cmp=compare_keys(key, value, attr_id, attr_len);

    if(op==EQUAL && cmp>0){
        return 1;
    }
    if(op==LESS_THAN && cmp>=0){
        return 1;
    }
    return 0;
}



/* Public ISAM API & Queries */

ISAM_ErrorCode ISAM_CreateIndex( const char *fileName, const char *attrName, const int attrLen ) {
    /* Validate inputs */
    if ( fileName == NULL || fileName[0] == '\0'){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    int attr_id = resolve_attr_id(attrName, attrLen);
    if (attr_id < 0){
        ISAM_errno = ISAM_ERROR;
        return  ISAM_ERROR;
    }

    /* Build <fileName>-<attrName>.isam */
    char index_name[sizeof(open_files[0].filename)];
    int written = snprintf(index_name, sizeof(index_name), "%s-%s.isam", fileName, attrName);
    if ( written < 0 || (size_t)written >= sizeof(index_name)){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Reject if the file already exists */
    if (access(index_name, F_OK) == 0){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Create and open the bf file */
    if ( BF_CreateFile(index_name) != BF_OK){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    int desc = -1;
    if (BF_OpenFile(index_name, &desc) != BF_OK){
        //rollback empty file
        remove(index_name);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Allocate block 0 */
    BF_Block *block0 = NULL;
    BF_Block_Init(&block0);
    if ( block0 == NULL ){
        BF_CloseFile(desc);
        remove(index_name);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    
    
    if ( isam_bf_allocate_block(desc, block0) != BF_OK ){
        BF_Block_Destroy(&block0);
        BF_CloseFile(desc);
        remove(index_name);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Zero block0 and populate isam info metadata */
    char *data = BF_Block_GetData(block0);
    if(data == NULL){
        isam_bf_unpin_block(block0);
        BF_Block_Destroy(&block0);
        BF_CloseFile(desc);
        remove(index_name);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }
    memset(data, 0, BF_BLOCK_SIZE);


    ISAM_info info;
    memset(&info, 0, sizeof(ISAM_info));
    strncpy(info.magic, ISAM_MAGIC, sizeof(info.magic) - 1);
    info.attr_id=attr_id;
    strncpy(info.attr_name, attrName, sizeof(info.attr_name) - 1);
    info.attr_len= attrLen;
    info.entry_size= attrLen + sizeof(int);
    info.max_entries_per_block = (BF_BLOCK_SIZE - ISAM_BLOCK_HEADER_SIZE) / info.entry_size;
    info.level1_blocks= 0;
    info.level2_start_block= 0;
    info.level2_blocks= 0;
    info.is_sorted= 0;
    info.total_entries= 0;

    memcpy(data, &info, sizeof(ISAM_info));

    /* Mark dirty, unpin, destroy handel, close */
    BF_Block_SetDirty(block0);
    BF_ErrorCode unpin_err, close_err;
    unpin_err = isam_bf_unpin_block(block0);
    BF_Block_Destroy(&block0);
    close_err = BF_CloseFile(desc);

    if (unpin_err != BF_OK || close_err != BF_OK){
        remove(index_name);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    ISAM_errno = ISAM_OK;
    return ISAM_OK;

}

ISAM_ErrorCode ISAM_DestroyIndex(const char *IndexFileName) {
    if ( IndexFileName == NULL || IndexFileName[0] == '\0' ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    if ( is_file_open(IndexFileName) == 1){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    if ( remove(IndexFileName) != 0){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    ISAM_errno = ISAM_OK;
    return ISAM_OK;
}

ISAM_ErrorCode ISAM_OpenIndexFile(const char *IndexFileName, int *IndexFileDesc) {
    /* Validate arguments */
    if ( IndexFileName == NULL || IndexFileName[0] == '\0' || IndexFileDesc == NULL){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    if (strlen(IndexFileName) >= sizeof(open_files[0].filename)){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Reserve a free slot index in open files*/
    int slot_index = find_free_slot();
    if (slot_index <0 ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Open bf file and confirm block0 exists */
    int desc = -1;
    if ( BF_OpenFile(IndexFileName, &desc) != BF_OK){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    int num_blocks = 0;
    if ( BF_GetBlockCounter(desc, &num_blocks) != BF_OK || num_blocks < 1 ){
        BF_CloseFile(desc);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Initialize handle and pin block0 */
    BF_Block *block0 = NULL;
    BF_Block_Init(&block0);
    if ( block0 == NULL ){
        BF_CloseFile(desc);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    if ( isam_bf_get_block(desc, 0, block0) != BF_OK){
        BF_Block_Destroy(&block0);
        BF_CloseFile(desc);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    char *data = BF_Block_GetData(block0);
    if (data == NULL ){
        isam_bf_unpin_block(block0);
        BF_Block_Destroy(&block0);
        BF_CloseFile(desc);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Validate isam info metadata */
    ISAM_info *info = (ISAM_info *)data;
    int valid = 1;

    if (strncmp(info->magic, ISAM_MAGIC, sizeof(info->magic)) != 0) {
        valid = 0;
    } else if (info->attr_name[sizeof(info->attr_name) - 1] != '\0') {
        valid = 0;
    } else if (info->attr_id < 0 || resolve_attr_id(info->attr_name, info->attr_len) != info->attr_id) {
        valid = 0;
    } else if (info->entry_size != info->attr_len + (int)sizeof(int)) {
        valid = 0;
    } else if (info->max_entries_per_block != (BF_BLOCK_SIZE - ISAM_BLOCK_HEADER_SIZE) / info->entry_size) {
        valid = 0;
    } else if (info->level1_blocks < 0 || info->level2_start_block < 0 || info->level2_blocks < 0 || info->total_entries < 0) {
        valid = 0;
    } else if (info->is_sorted != 0 && info->is_sorted != 1) {
        valid = 0;
    } else if (1L + (long)info->level1_blocks + (long)info->level2_blocks > (long)num_blocks) {
        valid = 0;
    }

    if ( valid == 0){
        isam_bf_unpin_block(block0);
        BF_Block_Destroy(&block0);
        BF_CloseFile(desc);
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* register active slot(block0 stays pinned)*/
    memset(&open_files[slot_index], 0, sizeof(ISAM_OpenFile));
    open_files[slot_index].in_use = 1;
    open_files[slot_index].fileDesc = desc;
    strncpy(open_files[slot_index].filename, IndexFileName, sizeof(open_files[slot_index].filename) - 1);
    open_files[slot_index].block0 = block0;
    open_files[slot_index].info = info;
    open_files[slot_index].meta_dirty = 0;

    *IndexFileDesc = desc;
    ISAM_errno = ISAM_OK;
    return ISAM_OK;
}

ISAM_ErrorCode ISAM_CloseIndexFile(int IndexFileDesc) {
    /* Locate active open file slot */
    ISAM_OpenFile *slot = find_slot_by_fd(IndexFileDesc);
    if ( slot == NULL ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    int failed = 0;
    int desc = slot->fileDesc;

    /* Flush block0 if metadata changed and then upin, destroy handle */
    if ( slot->block0 != NULL ){
        if ( slot->meta_dirty != 0 ){
            BF_Block_SetDirty(slot->block0);
        }

        if( isam_bf_unpin_block(slot->block0) != BF_OK){
            failed = 1;
        }

        BF_Block_Destroy(&slot->block0);
        

    }else{
        failed = 1;
    }

    /* close underlying bf file ragardless of unpin outcome */
    if ( BF_CloseFile(desc) != BF_OK ){
        failed = 1;
    }

    /* Always release and wipe the open file table slot */
    memset(slot, 0, sizeof(ISAM_OpenFile));

    if(failed != 0 ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    ISAM_errno = ISAM_OK;
    return ISAM_OK;
    
}

ISAM_ErrorCode ISAM_InsertEntry( int IndexFileDesc, void *entryValue, void *entryBlockID ) {
    /* Validate arguments, active slot */
    if ( entryValue == NULL || entryBlockID == NULL ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    ISAM_OpenFile *slot = find_slot_by_fd(IndexFileDesc);
    if( slot == NULL || slot->info == NULL ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    int data_block_id = -1;
    memcpy(&data_block_id, entryBlockID, sizeof(int));
    if ( data_block_id <0 ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    ISAM_info *info = slot->info;

    /* Reject inserts on an already sorted ISAM index */
    if ( info->is_sorted != 0){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Initiate one temporary bf block for level 1 */
    BF_Block *block_l1 = NULL;
    BF_Block_Init(&block_l1);
    if ( block_l1 == NULL ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    int desc = slot->fileDesc;
    char *data = NULL;
    int count = 0, allocated_new = 0;

    /* Pin the last level1 block or allocate a new one if it is empty or full */
    if ( info->level1_blocks == 0){
        if ( isam_bf_allocate_block(desc, block_l1) != BF_OK ){
            BF_Block_Destroy(&block_l1);
            ISAM_errno = ISAM_ERROR;
            return ISAM_ERROR;
        }

        data = BF_Block_GetData(block_l1);
        if ( data == NULL ){
            isam_bf_unpin_block(block_l1);
            BF_Block_Destroy(&block_l1);
            ISAM_errno = ISAM_ERROR;
            return ISAM_ERROR;
        }

        memset(data, 0, BF_BLOCK_SIZE);
        count = 0;
        allocated_new = 1;
    }else{
        if ( isam_bf_get_block(desc, info->level1_blocks, block_l1) != BF_OK ){
            BF_Block_Destroy(&block_l1);
            ISAM_errno = ISAM_ERROR;
            return ISAM_ERROR;
        }

        data = BF_Block_GetData(block_l1);
        if ( data == NULL ){
            isam_bf_unpin_block(block_l1);
            BF_Block_Destroy(&block_l1);
            ISAM_errno = ISAM_ERROR;
            return ISAM_ERROR;
        }

        count = get_num_entries(data);
        if ( count < 0 || count > info->max_entries_per_block ){
            isam_bf_unpin_block(block_l1);
            BF_Block_Destroy(&block_l1);
            ISAM_errno = ISAM_ERROR;
            return ISAM_ERROR;
        }

        if (count == info->max_entries_per_block ){
            /* unpin full block before allocating a new one in block l1 */
            if ( isam_bf_unpin_block(block_l1) != BF_OK ){
                BF_Block_Destroy(&block_l1);
                ISAM_errno = ISAM_ERROR;
                return ISAM_ERROR;
            }

            if ( isam_bf_allocate_block(desc, block_l1) != BF_OK ){
                BF_Block_Destroy(&block_l1);
                ISAM_errno = ISAM_ERROR;
                return ISAM_ERROR;
            }

            /* re fetch data pointer ( old one died on unpin )*/
            data = BF_Block_GetData(block_l1);
            if ( data == NULL ){
                isam_bf_unpin_block(block_l1);
                BF_Block_Destroy(&block_l1);
                ISAM_errno = ISAM_ERROR;
                return ISAM_ERROR;
            }

            memset(data, 0, BF_BLOCK_SIZE);
            count = 0;
            allocated_new = 1;
        }
        
    }

    /* write pair into slot count */
    write_entry(data, count, info->attr_id, info->attr_len, entryValue, data_block_id);
    set_num_entries(data, count + 1 );
    BF_Block_SetDirty(block_l1);

    /* commit block0 metadata */
    if ( allocated_new != 0 ){
        info->level1_blocks = info->level1_blocks + 1;
    }
    info->total_entries = info->total_entries + 1;
    slot->meta_dirty = 1;

    /* unpin, destroy temp l1 */
    BF_ErrorCode error = isam_bf_unpin_block(block_l1);
    BF_Block_Destroy(&block_l1);

    if ( error != BF_OK ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    ISAM_errno = ISAM_OK;
    return ISAM_OK;
}

ISAM_ErrorCode ISAM_SortAscending(int IndexFileDesc) {
    /* Days 3-6 */
    (void)IndexFileDesc;
    ISAM_errno = ISAM_ERROR;
    return ISAM_ERROR;
}

ISAM_ErrorCode ISAM_GetNextEntry(int IndexFileDesc, void *value, int operation, int *retBlockID){
    /* Ελέγχοςγια τους δείκτες εξόδου και τιμής και οτι ο τελεστής op επιτρέπεται*/
    if(value==NULL || retBlockID==NULL || !is_valid_op(operation)){
        ISAM_errno=ISAM_ERROR;
        return ISAM_ERROR;
    }

    /*Βρίσκουμε το ανοιχτό αρχείο ISAM στη μνήμη*/
    ISAM_OpenFile *slot=find_slot_by_fd(IndexFileDesc);
    if(slot==NULL || slot->info==NULL){
        ISAM_errno=ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Κρατάμε τοπικούς δείκτες για τα metadata του αρχείου και την κατάσταση του iterator*/
    ISAM_info *info=slot->info;
    ISAM_Iterator *it=&slot->iter;

    /* Αν το ευρετήριο δεν έχει εγγραφές ή blocks 1ου επιπέδου δεν έχουμε αποτέλεσμα */
    if(info->total_entries<=0 || info->level1_blocks<=0){
        it->active=0;
        ISAM_errno=ISAM_EOVAL;
        return ISAM_EOVAL;
    }

    /* Αν είναι νέα αναζήτηση αρχικοποιούμε ξανά τη θέση εκκίνησης */
    if(iter_query_changed(it, value, operation, info->attr_id, info->attr_len)){
        iter_save_query(it, value, operation, info->attr_id, info->attr_len);

        /*Αν είναι ταξινομημένος ο δείκτης*/
        if(info->is_sorted){
        /*Το LESS_THAN ξεκινά από την αρχή του Level 1*/
            if(operation==LESS_THAN){
                it->current_block=1;
            }else if(operation==EQUAL){ /*τα EQUAL και GREATER_THAN ζητούν από το Level 2 το κατάλληλο block εκκίνησης*/
                it->current_block=find_l1_start_block_sorted(slot, value, 1);
            }else{
                it->current_block=find_l1_start_block_sorted(slot, value, 0);
            }
        }else{
            /*Σε αταξινόμητο δείκτη σαρώνουμε σειριακά από το πρώτο block του Level 1*/
            it->current_block=1;
        }

        /* Θέτουμε -1 ώστε στο πρώτο βήμα να ελεγχθεί το slot 0*/
        it->current_slot=-1;
    }

    /* Δεσμεύουμε μία δομή BF_Block για να καρφιτσώνουμε μόνο ένα block τη φορά. */
    BF_Block *block=NULL;
    BF_Block_Init(&block);
    if(block==NULL){
        ISAM_errno=ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Σαρώνουμε τα blocks του Level 1 από το τρέχον block μέχρι το τελευταίο block του Level 1. */
    for(int b=it->current_block; b<=info->level1_blocks; b++){
        /* Καρφιτσώνουμε το block b του αρχείου ISAM*/
        if(isam_bf_get_block(IndexFileDesc, b, block) != BF_OK){
            BF_Block_Destroy(&block);
            ISAM_errno=ISAM_ERROR;
            return ISAM_ERROR;
        }

        char *data=BF_Block_GetData(block);
        int num_entries=get_num_entries(data);

        /* Αν συνεχίζουμε στο ίδιο block, πάμε στο επόμενο slot από εκεί που μείναμε, αλλιώς από το 0. */
        int start_slot=0;
        if(b==it->current_block){
            start_slot=it->current_slot+1;
        }

        for(int s=start_slot; s<num_entries; s++){
            char *entry=get_slot_ptr(data, s, info->entry_size);

            if(entry==NULL){
                continue;
            }

            /* Σε ταξινομημένο ευρετήριο, αν περάσουμε το όριο της τιμής, σταματάμε νωρίς*/
            if(info->is_sorted && should_stop_early_sorted(entry, value, operation, info->attr_id, info->attr_len)){
                isam_bf_unpin_block(block);
                BF_Block_Destroy(&block);
                it->active=0;

                ISAM_errno=ISAM_EOVAL;
                return ISAM_EOVAL;
            }

            /* Αν η καταχώρηση ικανοποιεί τη συνθήκη, αποθηκεύουμε θέση, επιστρέφουμε το blockID του αρχείου δεδομένων και κάουμε unpin το block πριν βγούμε. */
            if(key_matches_op(entry, value, operation, info->attr_id, info->attr_len)){
                int heap_bid=read_entry_block_id(entry, info->attr_len);
                it->current_block=b;
                it->current_slot=s;
                *retBlockID=heap_bid;

                if(isam_bf_unpin_block(block)!=BF_OK){
                    BF_Block_Destroy(&block);
                    ISAM_errno=ISAM_ERROR;
                    return ISAM_ERROR;
                }

                BF_Block_Destroy(&block);
                ISAM_errno=ISAM_OK;
                return ISAM_OK;
            }
        }

        /* Αν δεν βρέθηκε ταίρι στο block b, το κάνουμε unpin πριν περάσουμε στο επόμενο. */
        if(isam_bf_unpin_block(block)!=BF_OK){
            BF_Block_Destroy(&block);
            ISAM_errno=ISAM_ERROR;
            return ISAM_ERROR;
        }
    }

    /* Αν φτάσαμε εδώ χωρίς άλλο ταίρι, κλείνουμε τον iterator και επιστρέφουμε ISAM_EOVAL*/
    BF_Block_Destroy(&block);
    it->active=0;
    ISAM_errno=ISAM_EOVAL;
    return ISAM_EOVAL;
}


void ISAM_PrintError(char *ErrorString) {
    const char *message = NULL;

    switch (ISAM_errno)
    {
    case ISAM_OK:
        message = "no error";
        break;
    case ISAM_ERROR:
        message = "General ISAM error";
        break;
    case ISAM_EOVAL:
        message = "No more matching entries";
        break;
    case ISAM_EOF:
        message = "End of ISAM file reached";
        break;
    default:
        message = "Unknown ISAM error";
        break;
    }

    if ( ErrorString != NULL && ErrorString[0] != '\0'){
        fprintf(stderr, "%s: %s\n", ErrorString, message);
    }else{
        fprintf(stderr, "%s\n", message);
    }
}

void ISAM_Close(void) {
    int errored = 0;

    for ( int i = 0; i < BF_MAX_OPEN_FILES; i++){
        if ( open_files[i].in_use == 1){
            if ( ISAM_CloseIndexFile(open_files[i].fileDesc) != ISAM_OK){
                errored = 1;
            }
        }
    }

    if ( errored != 0){
        ISAM_errno = ISAM_ERROR;
    }else{
        ISAM_errno = ISAM_OK;
    }
}