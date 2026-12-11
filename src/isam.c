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
static BF_ErrorCode isam_bf_get_block(int desc, int block_num, BF_Block *block) {
    
    if ( block == NULL || desc < 0 || block_num < 0){
        return BF_ERROR;
    }

    BF_ErrorCode return_val = BF_GetBlock(desc, block_num, block);

    if (return_val == BF_OK ){
        total_ios = total_ios + 1;
        debug_pinned_count = debug_pinned_count + 1;
    }

    return return_val;
}

/* Calls BF_AllocateBlock, increments total_ios and debug_pinned_count on BF_OK. */
static BF_ErrorCode isam_bf_allocate_block(int desc, BF_Block *block) {
    if ( block == NULL || desc < 0 ){
        return BF_ERROR;
    }

    BF_ErrorCode return_val = BF_AllocateBlock(desc, block);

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
static ISAM_OpenFile *find_slot_by_desc(int desc) {
    
    if ( desc < 0){ return NULL; }

    for ( int i = 0; i < BF_MAX_OPEN_FILES; i++){
        if ( open_files[i].in_use == 1 && open_files[i].fileDesc ==desc ){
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


/* Sort helpers */

/* map index to a byte pointer in ptrs*/
static char *chunk_entry_ptr(char **ptrs, int idx, const ISAM_info *info ){
    
    if ( ptrs == NULL || info == NULL || idx < 0 || info->max_entries_per_block <=0 ) {
        return NULL;
    }
    
    /* map 1d virtual index */
    int block = idx / info->max_entries_per_block;
    int slot = idx % info->max_entries_per_block;
    return get_slot_ptr(ptrs[block], slot, info->entry_size);
}

/* Swap 2 entries in place using a stack buffer */
static void swap_entries(char *a, char *b, int entry_size ){
    
    if ( a == NULL || b == NULL || a == b || entry_size <= 0 || entry_size > 32){
        return;
    }

    /* swap in place using a fixed stack */
    char tmp[32];
    memcpy( tmp, a, entry_size );
    memcpy(a, b, entry_size );
    memcpy( b, tmp, entry_size );

}

/* Restores max-heap order from `root` in [0..heap_size-1] across pinned blocks,
 * iteratively swapping with the larger child in place (O(log N), no malloc). */
static void heap_sift_down( char **ptrs, int heap_size,int root, const ISAM_info *info ){
    
    if ( ptrs == NULL || info == NULL ){
        return;
    }
    
    /* Iteratively push root down*/
    while (1){
        int left = 2 * root + 1;
        int right = left + 1;
        int largest = root;
        /* Compare left against the current largests */
        if ( left < heap_size) {
            char *left_ptr = chunk_entry_ptr(ptrs, left, info);
            char *largest_ptr = chunk_entry_ptr(ptrs, largest, info);
            if ( compare_entries(left_ptr, largest_ptr, info->attr_id, info->attr_len)  > 0){
                largest = left;
            }
        }

        /* compare right against current largest */
        if ( right < heap_size ) {
            char *right_ptr = chunk_entry_ptr(ptrs, right, info);
            char *largest_ptr = chunk_entry_ptr(ptrs, largest, info);
            if ( compare_entries(right_ptr, largest_ptr, info->attr_id, info->attr_len)  > 0){
                largest = right;
            }
        }

        /* stop if root is the largest */
        if ( largest == root ){
            break;
        }

        /* swap root with largest and continue*/
        char *root_ptr = chunk_entry_ptr(ptrs, root, info);
        char *largest_ptr = chunk_entry_ptr(ptrs, largest, info);
        swap_entries(root_ptr, largest_ptr, info->entry_size);
        root = largest;
    }
}

/* Sorts `total_entries` across K <= M pinned L1 blocks ascending in place:
 * builds a max-heap, then extracts max to the end (O(N log N), zero malloc). */
static void heapsort_chunk(char **ptrs, int total_entries, const ISAM_info *info){
    /* entries= 0 , 1 dont need sorting */
    if(total_entries <= 1 || ptrs == NULL || info == NULL ){
        return;
    }

    /* build max heap bottop up */
    for ( int i = (total_entries/2) -1; i >= 0; i--){
        heap_sift_down(ptrs, total_entries, i, info);
    }

    /* move max to the end and shrink the heap */
    for (int i = total_entries -1; i > 0; i--){
        char *first_ptr = chunk_entry_ptr(ptrs, 0, info);
        char *end_ptr = chunk_entry_ptr(ptrs, i, info);
        swap_entries(first_ptr, end_ptr, info->entry_size);
        heap_sift_down(ptrs, i, 0, info);
    }
}

/*
 * Tracks the reading progress of a single sorted "run" (a consecutive slice
 * of already-sorted blocks inside the input file) during a multi-way merge.
 * We only store tiny metadata here—never actual entries—so we never malloc()
 * or copy records out of the BF buffer pool.
 */
typedef struct MergeCursor {
    long cur_block;   /* 0-based logical block index currently pinned for this run */
    long end_block;   /* exclusive logical block index where this run ends */
    int  cur_slot;    /* index of the next unread entry inside cur_block */
    int  num_entries; /* total number of valid entries stored in cur_block */
    int  active;      /* 1 = this run still has unread entries, 0 = run is finished */
} MergeCursor;

/*
 * Merges one group of up to W = (M - 1) adjacent sorted runs from `in_desc`
 * into a single larger sorted run appended to `out_desc`.
 *
 * Parameters:
 *   in_desc      - BF file descriptor to read sorted runs from (.isam on Pass 1, temp file later)
 *   in_base      - starting physical block offset in in_desc (1 for .isam because Block 0 is metadata; 0 for temp files)
 *   out_desc     - BF file descriptor of the output temp file receiving the merged run
 *   group_start  - logical block index where the 1st run of this merge group begins
 *   run_len      - length (in blocks) of each input run in the current pass
 *   total_blocks - total number of Level 1 blocks (L1); clamps the last shorter run
 *   W            - max runs merged at once (M - 1, leaving 1 buffer slot for out_buf)
 *   info         - ISAM metadata (entry_size, max_entries_per_block, attr_id, attr_len)
 *   in_bufs      - array of W pre-initialized BF_Block* handles (1 pinned block per input run)
 *   out_buf      - 1 pre-initialized BF_Block* handle for writing merged output blocks
 *
 * Pin budget: at most W input blocks + 1 output block = M blocks pinned at any instant.
 * Returns 0 on success, -1 on any BF or bounds error (with all blocks cleanly unpinned).
 */
static int merge_run_group(int in_desc, long in_base, int out_desc, long group_start, long run_len, long total_blocks, int W, const ISAM_info *info, BF_Block **in_bufs, BF_Block *out_buf) {
    /* Guard against invalid pointers or buffer-count bounds before touching stack arrays */
    if (info == NULL || in_bufs == NULL || out_buf == NULL || W <= 0 || W >= ISAM_BUFFERS_FOR_SORTING || run_len <= 0 || total_blocks <= 0) {
        return -1;
    }

    /*
     * Per-run state arrays (zero-initialized so error rollback never sees garbage):
     *   cursors[i]   -> reading position of run i
     *   in_ptrs[i]   -> raw byte pointer into the pinned BF buffer of run i's current block
     *   in_pinned[i] -> 1 if in_bufs[i] currently holds a pinned block (needed for safe rollback)
     */
    MergeCursor cursors[ISAM_BUFFERS_FOR_SORTING];
    char *in_ptrs[ISAM_BUFFERS_FOR_SORTING];
    int in_pinned[ISAM_BUFFERS_FOR_SORTING];
    memset(cursors, 0, sizeof(cursors));
    memset(in_ptrs, 0, sizeof(in_ptrs));
    memset(in_pinned, 0, sizeof(in_pinned));

    int g = 0;           /* actual number of runs in this group (may be < W at the end of a pass) */
    int active_runs = 0; /* how many runs in this group still have entries left to merge */
    int out_pinned = 0;  /* 1 if out_buf currently holds an open output block waiting to be flushed */
    int out_count = 0;   /* how many merged entries have been written into out_buf so far */
    char *out_ptr = NULL;/* raw byte pointer into out_buf's 512-byte BF buffer */

    /*
     * STEP 1: Open each run in this group (up to W runs) by pinning its first block.
     * Run i covers logical blocks [group_start + i * run_len, min(start + run_len, total_blocks)).
     */
    for (int i = 0; i < W; i++) {
        long r_start = group_start + i * run_len;
        /* Stop if there are no more runs left in the file for this group */
        if (r_start >= total_blocks) {
            break;
        }

        /* Clamp the run's end block because the very last run in a pass is usually shorter */
        long r_end = r_start + run_len;
        if (r_end > total_blocks) {
            r_end = total_blocks;
        }

        /* Pin the first physical block (in_base + r_start) of run i into in_bufs[i] */
        if (isam_bf_get_block(in_desc, (int)(in_base + r_start), in_bufs[i]) != BF_OK) {
            goto cleanup_error;
        }
        in_pinned[i] = 1;

        /* Grab pointer to the 512-byte buffer contents */
        in_ptrs[i] = BF_Block_GetData(in_bufs[i]);
        if (in_ptrs[i] == NULL) {
            goto cleanup_error;
        }

        /* Read how many entries live in this block from its 4-byte header */
        int count = get_num_entries(in_ptrs[i]);
        if (count < 0 || count > info->max_entries_per_block) {
            goto cleanup_error;
        }

        /* Record initial cursor state pointing at slot 0 of run i's first block */
        cursors[i].cur_block = r_start;
        cursors[i].end_block = r_end;
        cursors[i].cur_slot = 0;
        cursors[i].num_entries = count;

        /* If the block is unexpectedly empty, immediately unpin and mark inactive; else activate */
        if (count == 0) {
            if (isam_bf_unpin_block(in_bufs[i]) != BF_OK) {
                goto cleanup_error;
            }
            in_pinned[i] = 0;
            in_ptrs[i] = NULL;
            cursors[i].active = 0;
        } else {
            cursors[i].active = 1;
            active_runs = active_runs + 1;
        }

        g = g + 1;
    }

    /*
     * STEP 2: K-way merge loop.
     * While at least one run still has unread entries, repeatedly pick the smallest
     * entry among the front elements of all active runs and emit it to out_buf.
     */
    while (active_runs > 0) {
        int best = -1;          /* index of the run holding the smallest current entry */
        char *best_ptr = NULL;  /* pointer to that smallest entry inside its pinned BF buffer */

        /* Scan all active runs to find the minimum current entry */
        for (int i = 0; i < g; i++) {
            if (cursors[i].active == 0) {
                continue;
            }

            /* Point directly at run i's current slot inside its pinned BF buffer */
            char *cand_ptr = get_slot_ptr(in_ptrs[i], cursors[i].cur_slot, info->entry_size);
            if (cand_ptr == NULL) {
                goto cleanup_error;
            }

            /* Keep the smaller entry (compares key ASC, then block_id ASC on ties) */
            if (best == -1 || compare_entries(cand_ptr, best_ptr, info->attr_id, info->attr_len) < 0) {
                best = i;
                best_ptr = cand_ptr;
            }
        }

        /*
         * Lazy output-block allocation: only allocate a fresh block in out_desc right
         * before writing an entry. This guarantees we never leave an empty trailing
         * block if the total number of entries is an exact multiple of max_entries_per_block.
         */
        if (out_pinned == 0) {
            if (isam_bf_allocate_block(out_desc, out_buf) != BF_OK) {
                goto cleanup_error;
            }
            out_pinned = 1;

            out_ptr = BF_Block_GetData(out_buf);
            if (out_ptr == NULL) {
                goto cleanup_error;
            }

            /* Zero out the new block so unused trailing bytes never contain garbage */
            memset(out_ptr, 0, BF_BLOCK_SIZE);
            out_count = 0;
        }

        /* Copy the winning entry's raw bytes directly from the input buffer to the output buffer */
        char *dest_ptr = get_slot_ptr(out_ptr, out_count, info->entry_size);
        if (dest_ptr == NULL) {
            goto cleanup_error;
        }
        memcpy(dest_ptr, best_ptr, info->entry_size);
        out_count = out_count + 1;

        /*
         * If the output block is now completely full, write its entry count into byte 0,
         * mark it dirty so libbf flushes it to disk, and unpin it to free the buffer slot.
         */
        if (out_count == info->max_entries_per_block) {
            set_num_entries(out_ptr, out_count);
            BF_Block_SetDirty(out_buf);
            if (isam_bf_unpin_block(out_buf) != BF_OK) {
                goto cleanup_error;
            }
            out_pinned = 0;
            out_ptr = NULL;
            out_count = 0;
        }

        /*
         * STEP 3: Advance the winning run's cursor to its next entry.
         * If we just consumed the last slot of its current block, we MUST unpin
         * in_bufs[best] first (libbf returns BF_ERROR if you re-pin a pinned handle),
         * then either pin the run's next block or retire the run if it reached end_block.
         */
        cursors[best].cur_slot = cursors[best].cur_slot + 1;
        if (cursors[best].cur_slot == cursors[best].num_entries) {
            /* Unpin exhausted block before reusing handle or ending run */
            if (isam_bf_unpin_block(in_bufs[best]) != BF_OK) {
                goto cleanup_error;
            }
            in_pinned[best] = 0;
            in_ptrs[best] = NULL;

            cursors[best].cur_block = cursors[best].cur_block + 1;
            if (cursors[best].cur_block < cursors[best].end_block) {
                /* Run still has more blocks: pin the next block into the same handle */
                if (isam_bf_get_block(in_desc, (int)(in_base + cursors[best].cur_block), in_bufs[best]) != BF_OK) {
                    goto cleanup_error;
                }
                in_pinned[best] = 1;

                /* Refresh data pointer (the old pointer died when we unpinned) */
                in_ptrs[best] = BF_Block_GetData(in_bufs[best]);
                if (in_ptrs[best] == NULL) {
                    goto cleanup_error;
                }

                int count = get_num_entries(in_ptrs[best]);
                if (count < 0 || count > info->max_entries_per_block) {
                    goto cleanup_error;
                }

                cursors[best].num_entries = count;
                cursors[best].cur_slot = 0;

                /* Safety check in case the next block has 0 entries */
                if (count == 0) {
                    if (isam_bf_unpin_block(in_bufs[best]) != BF_OK) {
                        goto cleanup_error;
                    }
                    in_pinned[best] = 0;
                    in_ptrs[best] = NULL;
                    cursors[best].active = 0;
                    active_runs = active_runs - 1;
                }
            } else {
                /* Run reached end_block: deactivate it so we stop scanning it */
                cursors[best].active = 0;
                active_runs = active_runs - 1;
            }
        }
    }

    /*
     * STEP 4: Flush the last output block if it is partially filled and still pinned.
     * (If total entries was an exact multiple of max_entries_per_block, it was already flushed.)
     */
    if (out_pinned == 1) {
        set_num_entries(out_ptr, out_count);
        BF_Block_SetDirty(out_buf);
        if (isam_bf_unpin_block(out_buf) != BF_OK) {
            goto cleanup_error;
        }
        out_pinned = 0;
    }

    return 0;

/*
 * Error rollback path: unpins every input/output block that is still pinned
 * so a mid-merge BF failure never leaks pinned slots in the buffer pool.
 */
cleanup_error:
    for (int i = 0; i < W; i++) {
        if (in_pinned[i] == 1) {
            isam_bf_unpin_block(in_bufs[i]);
        }
    }

    if (out_pinned == 1) {
        isam_bf_unpin_block(out_buf);
    }

    return -1;
}

static int build_level2(int isam_desc, const ISAM_info *info, int *out_l2_blocks){

    /* Validate arguments */
    if ( info == NULL || out_l2_blocks == NULL || info->level1_blocks <= 0 || isam_desc < 0 || info->max_entries_per_block <= 0){
        return -1;
    }

    /* Initiate 2 temporary bf block handles for l1 read and l2 write*/
    BF_Block *l1_buf = NULL;
    BF_Block *l2_buf = NULL;
    BF_Block_Init(&l1_buf);
    BF_Block_Init(&l2_buf);
    if ( l1_buf == NULL || l2_buf == NULL ){
        if ( l1_buf != NULL){
            BF_Block_Destroy(&l1_buf);
        }

        if ( l2_buf != NULL ){
            BF_Block_Destroy(&l2_buf);
        }

        return -1;
    }

    int l1_pinned = 0;
    int l2_pinned = 0;
    int l2_count = 0;
    int l2_blocks = 0;
    char *l2_ptr = NULL;

    /* Scan every sorted l1 block */
    for (int i = 1; i <= info->level1_blocks; i++){
        if ( isam_bf_get_block(isam_desc, i, l1_buf) != BF_OK ){
            goto cleanup_error;
        }
        l1_pinned = 1;

        char *l1_ptr = BF_Block_GetData(l1_buf);
        if (l1_ptr == NULL ){
            goto cleanup_error;
        }

        int l1_count = get_num_entries(l1_ptr);
        if ( l1_count <= 0 || l1_count > info->max_entries_per_block){
            goto cleanup_error;
        }

        /* slot 0 of a sorted l1 block is always its minium key */
        char *min_key_ptr = get_slot_ptr(l1_ptr, 0, info->entry_size);
        if ( min_key_ptr == NULL ){
            goto cleanup_error;
        }

        /* Allocate a new l2 block if none is currently open */
        if ( l2_pinned == 0 ){
            if ( isam_bf_allocate_block(isam_desc, l2_buf) != BF_OK ){
                goto cleanup_error;
            }

            l2_pinned = 1;

            l2_ptr = BF_Block_GetData(l2_buf);
            if ( l2_ptr == NULL ){
                goto cleanup_error;
            }

            memset(l2_ptr, 0, BF_BLOCK_SIZE);
            l2_count = 0;
            l2_blocks = l2_blocks + 1;
        }


        /* Append min key, i to l2 block and unpin l1 block */
        write_entry(l2_ptr, l2_count, info-> attr_id, info-> attr_len, min_key_ptr, i);
        l2_count = l2_count + 1;

        if ( isam_bf_unpin_block(l1_buf) != BF_OK ){
            goto cleanup_error;
        }

        l1_pinned = 0;

        /* flush l2 block if it filled up */
        if ( l2_count == info->max_entries_per_block ){
            set_num_entries(l2_ptr, l2_count );
            BF_Block_SetDirty(l2_buf);
            if ( isam_bf_unpin_block(l2_buf) != BF_OK ){
                goto cleanup_error;
            }
            l2_pinned = 0;
            l2_ptr = NULL;
            l2_count = 0;
        }
    }

    /* flush final partially filled l2 block */
    if ( l2_pinned == 1 ){
        set_num_entries(l2_ptr, l2_count);
        BF_Block_SetDirty(l2_buf);
        if ( isam_bf_unpin_block(l2_buf) != BF_OK ){
            goto cleanup_error;
        }

        l2_pinned = 0;
    }

    BF_Block_Destroy(&l1_buf);
    BF_Block_Destroy(&l2_buf);

    *out_l2_blocks = l2_blocks;

    return 0;
        

    cleanup_error:
        if ( l1_pinned == 1){
            isam_bf_unpin_block(l1_buf);
        }

        if ( l2_pinned == 1 ){
            isam_bf_unpin_block(l2_buf);
        }

        BF_Block_Destroy(&l1_buf);
        BF_Block_Destroy(&l2_buf);
        return -1;
    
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
    ISAM_OpenFile *slot = find_slot_by_desc(IndexFileDesc);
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

    ISAM_OpenFile *slot = find_slot_by_desc(IndexFileDesc);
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

/*
 * Sorts an entire ISAM index file in ascending order (by key, breaking ties by
 * heap block ID) and builds the Level 2 sparse directory on top of it.
 *
 * Why this looks complex (External Merge Sort):
 *   A disk file can have thousands of 512-byte blocks, while we are strictly
 *   allowed to pin at most M = ISAM_BUFFERS_FOR_SORTING blocks in RAM at once
 *   (not counting Block 0 metadata), and we cannot malloc() arrays to hold entries.
 *   So we sort the file in 3 phases directly inside libbf's pinned block buffers:
 *     Phase 1 - Sort small chunks of <= M blocks in place (producing sorted "runs").
 *     Phase 2 - Merge those runs together (M - 1) at a time using 2 ping-pong temp
 *               files until only 1 globally sorted run remains, then copy it back.
 *               (Skipped completely if the whole index already fits in <= M blocks.)
 *     Phase 3 - Build the Level 2 sparse directory at the end of the .isam file
 *               and update Block 0 metadata so queries can now use fast lookups.
 */
ISAM_ErrorCode ISAM_SortAscending(int IndexFileDesc) {
    /*
     * STEP 0: Validate the open file descriptor and handle trivial cases.
     */
    ISAM_OpenFile *slot = find_slot_by_desc(IndexFileDesc);
    if ( slot == NULL || slot->info == NULL ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    ISAM_info *info = slot->info;

    /* Spec requirement: sorting an already-sorted index is a harmless no-op */
    if ( info->is_sorted == 1 ){
        ISAM_errno = ISAM_OK;
        return ISAM_OK;
    }

    /* Empty index: nothing to sort and no Level 2 needed, just mark as sorted */
    if ( info->total_entries == 0 || info->level1_blocks == 0){
        info->level2_start_block = 0;
        info->level2_blocks = 0;
        info->is_sorted = 1;
        slot->meta_dirty = 1;
        slot->iter.active = 0; /* invalidate any old unsorted scan iterator */
        ISAM_errno = ISAM_OK;
        return ISAM_OK;
    }

    /*
     * Verify sorting buffer budget. We need at least 3 buffers (2 input runs +
     * 1 output buffer) to perform multi-way external merging.
     */
    int M = ISAM_BUFFERS_FOR_SORTING;
    if ( M < 3 ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    int l1 = info->level1_blocks; /* total number of Level 1 data blocks (blocks 1..l1) */
    int desc = slot->fileDesc;    /* BF file descriptor of the .isam file */

    /*
     * Prepare M reusable BF_Block handles and tracking arrays.
     *   bufs[i]       -> handle for the i-th pinned buffer slot
     *   ptrs[i]       -> raw byte pointer to the 512-byte payload of bufs[i]
     *   buf_pinned[i] -> 1 while bufs[i] is pinned (so error rollback never leaks pins)
     * Zero-initializing everything guarantees safe cleanup if any call fails early.
     */
    BF_Block *bufs[ISAM_BUFFERS_FOR_SORTING];
    char *ptrs[ISAM_BUFFERS_FOR_SORTING];
    int buf_pinned[ISAM_BUFFERS_FOR_SORTING];
    memset(bufs, 0, sizeof(bufs));
    memset(ptrs, 0, sizeof(ptrs));
    memset(buf_pinned, 0, sizeof(buf_pinned));

    /*
     * Two ping-pong temporary BF files (index 0 = A, index 1 = B) used only if
     * Phase 2 is needed. Using strictly 2 temp files prevents blowing past
     * BF_MAX_OPEN_FILES even when M = 3 creates hundreds of runs.
     */
    char tmp_name[2][128];
    memset(tmp_name, 0, sizeof(tmp_name));
    int tmp_desc[2] = { -1, -1 };   /* open BF file descriptors (-1 = closed) */
    int tmp_exists[2] = { 0, 0 };   /* 1 = file exists on disk and must be remove()'d */

    /* Allocate the M lightweight BF_Block wrapper structs once and reuse them */
    for ( int i = 0; i < M; i++){
        BF_Block_Init(&bufs[i]);
        if ( bufs[i] == NULL ){
            goto cleanup_error;
        }
    }

    /*
     * =========================================================================
     * PHASE 1: INITIAL RUN GENERATION (In-Place Virtual-Array Heapsort)
     * =========================================================================
     * Walk through Level 1 blocks (1..l1) in chunks of up to M blocks at a time.
     * For each chunk:
     *   1. Pin all K <= M blocks of the chunk simultaneously.
     *   2. Treat those K blocks as one contiguous array and Heapsort them in place.
     *   3. Mark all K blocks dirty (modified) and unpin them back to the .isam file.
     *
     * Result: Level 1 is now divided into sorted runs of M blocks each (the last
     * run may be shorter). If l1 <= M, the ENTIRE index is already sorted!
     */
    for ( int i = 1; i <= l1; i += M ){
        /* Number of blocks in this chunk (M for full chunks, fewer for the last) */
        int K = l1 - i + 1;
        if ( K > M ){
            K = M;
        }

        /* Pin all K blocks of this chunk and count how many entries they hold in total */
        int chunk_entries = 0;
        for ( int j = 0; j < K; j++){
            if ( isam_bf_get_block(desc, i + j, bufs[j]) != BF_OK ){
                goto cleanup_error;
            }
            buf_pinned[j] = 1;

            ptrs[j] = BF_Block_GetData(bufs[j]);
            if ( ptrs[j] == NULL ){
                goto cleanup_error;
            }

            int count = get_num_entries(ptrs[j]);
            if ( count < 0 || count > info->max_entries_per_block ){
                goto cleanup_error;
            }

            chunk_entries = chunk_entries + count;
        }

        /* Sort all entries across the K pinned buffers in ascending order (zero malloc) */
        heapsort_chunk(ptrs, chunk_entries, info);

        /* Write-mark and unpin all K blocks before moving to the next chunk */
        for ( int j = 0; j < K; j++ ){
            BF_Block_SetDirty(bufs[j]);
            if ( isam_bf_unpin_block(bufs[j]) != BF_OK ){
                goto cleanup_error;
            }
            buf_pinned[j] = 0;
            ptrs[j] = NULL;
        }
    }

    /*
     * =========================================================================
     * PHASE 2: (M - 1)-WAY MULTI-PASS MERGE (Multi-Run Path only: l1 > M)
     * =========================================================================
     * If l1 <= M, Phase 1 sorted the entire file in one chunk ("Fast Path"), so
     * we skip this entire block and create ZERO temporary files.
     *
     * Otherwise, we repeatedly merge groups of up to W = (M - 1) adjacent runs
     * into larger sorted runs (pinning W input blocks + 1 output block = M max):
     *   - Pass 1 reads runs straight from .isam (blocks 1..l1) and writes merged
     *     runs of length M*W into Temp File A.
     *   - Pass 2 reads from Temp File A and writes runs of length M*W^2 into Temp File B.
     *   - Pass 3 wipes Temp File A, reads from Temp File B, and writes into Temp File A.
     *   - Repeats until run_len >= l1 (meaning the entire file is 1 single sorted run).
     */
    if ( l1 > M ){
        int W = M - 1;       /* max runs merged simultaneously (1 slot reserved for output) */
        long run_len = (long)M; /* current sorted run length in blocks (64-bit avoids overflow) */

        /*
         * Build unique hidden temp filenames scoped by process ID and file descriptor
         * so concurrent runs or leftover files from a previous crash never collide.
         */
        snprintf(tmp_name[0], sizeof(tmp_name[0]), ".isam_sort_%ld_%d_A.tmp", (long)getpid(), desc);
        snprintf(tmp_name[1], sizeof(tmp_name[1]), ".isam_sort_%ld_%d_B.tmp", (long)getpid(), desc);
        remove(tmp_name[0]);
        remove(tmp_name[1]);

        /* Create and open Temp File 0 (A) to receive Pass 1's merged output */
        if ( BF_CreateFile(tmp_name[0]) != BF_OK ){
            goto cleanup_error;
        }
        tmp_exists[0] = 1;
        if ( BF_OpenFile(tmp_name[0], &tmp_desc[0]) != BF_OK ){
            goto cleanup_error;
        }

        /*
         * Pass 1 starts reading directly from the .isam file:
         *   in_base = 1 because Level 1 starts at physical block 1 (block 0 is metadata).
         * On all subsequent passes we read from a temp file, where in_base = 0.
         */
        int in_desc = desc;
        long in_base = 1;
        int out_idx = 0;      /* currently writing to tmp_desc[0] (Temp File A) */
        int final_desc = -1;  /* will hold the fd containing the final sorted run */

        /* Keep doing merge passes until one run covers all l1 blocks */
        while ( run_len < (long)l1 ){
            /* Each merge group consumes up to W consecutive runs -> W * run_len blocks */
            long group_step = (long)W * run_len;

            /* Merge every group of up to W runs in this pass into tmp_desc[out_idx] */
            for ( long i = 0; i < (long)l1; i += group_step ){
                /* bufs[0..W-1] are the W input buffers; bufs[W] is the 1 output buffer */
                if ( merge_run_group(in_desc, in_base, tmp_desc[out_idx], i, run_len, (long)l1, W, info, bufs, bufs[W]) != 0 ){
                    goto cleanup_error;
                }
            }

            /* Every merged run is now W times longer than before */
            run_len = run_len * (long)W;

            /* If a single run now spans all l1 blocks, merging is complete! */
            if ( run_len >= (long)l1 ){
                final_desc = tmp_desc[out_idx];
                break;
            }

            /*
             * More passes are needed -> flip ping-pong roles:
             *   - The file we JUST wrote (`out_idx`) becomes the next pass's INPUT.
             *   - The OTHER temp slot (`1 - out_idx`) is closed, deleted, and
             *     recreated empty so it becomes the next pass's clean OUTPUT
             *     (preventing stale blocks from 2 passes ago from lingering).
             */
            int next_in_idx = out_idx;
            int next_out_idx = 1 - out_idx;

            /* Close the other temp file if it was open from an earlier pass */
            if ( tmp_desc[next_out_idx] != -1 ){
                if ( BF_CloseFile(tmp_desc[next_out_idx]) != BF_OK ){
                    goto cleanup_error;
                }
                tmp_desc[next_out_idx] = -1;
            }

            /* Delete old contents of the other temp file so it starts fresh at block 0 */
            if ( tmp_exists[next_out_idx] == 1 ){
                remove(tmp_name[next_out_idx]);
                tmp_exists[next_out_idx] = 0;
            }

            /* Recreate and open the other temp file as an empty output target */
            if ( BF_CreateFile(tmp_name[next_out_idx]) != BF_OK ){
                goto cleanup_error;
            }
            tmp_exists[next_out_idx] = 1;

            if ( BF_OpenFile(tmp_name[next_out_idx], &tmp_desc[next_out_idx]) != BF_OK ){
                goto cleanup_error;
            }

            /* Point the next pass's reader at the file we just finished writing */
            in_desc = tmp_desc[next_in_idx];
            in_base = 0;          /* temp files have no metadata block, so they start at block 0 */
            out_idx = next_out_idx;
        }

        /* Sanity check: final_desc must point to the temp file holding the sorted run */
        if ( final_desc < 0 ){
            goto cleanup_error;
        }

        /*
         * PHASE 3a: WRITE-BACK TO .isam
         * Copy the fully sorted blocks 0 .. l1-1 from `final_desc` back into the
         * .isam file's Level 1 blocks 1 .. l1. Only 2 blocks are pinned at a time
         * (bufs[0] for reading the temp block, bufs[1] for overwriting the .isam block).
         */
        for ( int i = 0; i < l1; i++ ){
            if ( isam_bf_get_block(final_desc, i, bufs[0]) != BF_OK ){
                goto cleanup_error;
            }
            buf_pinned[0] = 1;

            if ( isam_bf_get_block(desc, i + 1, bufs[1]) != BF_OK ){
                goto cleanup_error;
            }
            buf_pinned[1] = 1;

            char *src = BF_Block_GetData(bufs[0]);
            char *dst = BF_Block_GetData(bufs[1]);
            if ( src == NULL || dst == NULL ){
                goto cleanup_error;
            }

            /* Copy entire 512-byte block (4-byte entry count header + all packed entries) */
            memcpy(dst, src, BF_BLOCK_SIZE);
            BF_Block_SetDirty(bufs[1]);

            /* Unpin both blocks immediately before moving to the next block */
            if ( isam_bf_unpin_block(bufs[1]) != BF_OK ){
                goto cleanup_error;
            }
            buf_pinned[1] = 0;

            if ( isam_bf_unpin_block(bufs[0]) != BF_OK ){
                goto cleanup_error;
            }
            buf_pinned[0] = 0;
        }

        /* Close and delete both temporary files so zero scratch files remain on disk */
        for ( int t = 0; t < 2; t++ ){
            if ( tmp_desc[t] != -1 ){
                if ( BF_CloseFile(tmp_desc[t]) != BF_OK ){
                    goto cleanup_error;
                }
                tmp_desc[t] = -1;
            }
            if ( tmp_exists[t] == 1 ){
                remove(tmp_name[t]);
                tmp_exists[t] = 0;
            }
        }
    }

    /* Destroy all M temporary BF_Block handles now that Phases 1 and 2 are finished */
    for ( int i = 0; i < M; i++ ){
        BF_Block_Destroy(&bufs[i]);
        bufs[i] = NULL;
    }

    /*
     * =========================================================================
     * PHASE 3b: BUILD LEVEL 2 SPARSE DIRECTORY & COMMIT METADATA
     * =========================================================================
     * Now that Level 1 blocks 1..l1 are globally sorted ascending, scan them once
     * to append the Level 2 sparse directory immediately after block l1. Each Level 2
     * entry stores (slot 0's min_key of L1 block b, b) using only 2 pinned blocks.
     */
    int l2_blocks = 0;
    if ( build_level2(desc, info, &l2_blocks) != 0 ){
        ISAM_errno = ISAM_ERROR;
        return ISAM_ERROR;
    }

    /* Update Block 0 metadata in RAM and flag it dirty so Close flushes it to disk */
    info->level2_start_block = l1 + 1;
    info->level2_blocks = l2_blocks;
    info->is_sorted = 1;
    slot->meta_dirty = 1;
    slot->iter.active = 0; /* reset any prior unsorted iterator so next query uses Level 2 */

    ISAM_errno = ISAM_OK;
    return ISAM_OK;

/*
 * Error rollback path: safely unpins every still-pinned block, destroys all
 * initialized BF_Block handles, and closes/deletes any temp files created so far,
 * leaving info->is_sorted == 0 and leaking zero resources.
 */
cleanup_error:
    for ( int i = 0; i < M; i++ ){
        if ( buf_pinned[i] == 1 ){
            isam_bf_unpin_block(bufs[i]);
        }
        if ( bufs[i] != NULL ){
            BF_Block_Destroy(&bufs[i]);
            bufs[i] = NULL;
        }
    }

    for ( int t = 0; t < 2; t++ ){
        if ( tmp_desc[t] != -1 ){
            BF_CloseFile(tmp_desc[t]);
            tmp_desc[t] = -1;
        }
        if ( tmp_exists[t] == 1 ){
            remove(tmp_name[t]);
            tmp_exists[t] = 0;
        }
    }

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
    ISAM_OpenFile *slot=find_slot_by_desc(IndexFileDesc);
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