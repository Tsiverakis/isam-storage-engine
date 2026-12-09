#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bf.h"
#include "block_records.h"
#include "hp_file.h"
#include "record.h"
#include "isam.h"
/* helper: function that checks if a bf function executed successfully*/
#define CALL_BF(call)         \
  {                           \
    BF_ErrorCode code = call; \
    if (code != BF_OK) {      \
      BF_PrintError(code);    \
      return HP_ERROR;        \
    }                         \
  }

  /* fixed-size table mapping open fileDesc, pinned Block 0 and HP_info* */
typedef struct {
  int in_use;
  int fileDesc;
  BF_Block *block0;
  HP_info *info;
} OpenFileSlot;



static BF_ErrorCode hp_bf_get_block(int fd, int block_num, BF_Block *block);
static BF_ErrorCode hp_bf_allocate_block(int fd, BF_Block *block);
static int record_matches_predicate(const Record *rec, int attr_id, int op, const void *value);
static const void *record_attr_ptr(const Record *rec, int attr_id);


static OpenFileSlot open_files[BF_MAX_OPEN_FILES];

/* helper: Find the active slot for an open fileDesc */
static OpenFileSlot* get_open_slot(int fileDesc) {
  /* iterate through the in-memory open file table to locate the specific 
   * slot tracking the given fileDesc
   */
  for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
    if (open_files[i].in_use && open_files[i].fileDesc == fileDesc) {
      return &open_files[i];
    }
  }
  return NULL;
}

/* helper: Grab an empty slot during HP_OpenFile */
static OpenFileSlot* allocate_open_slot(void) {
  /* scan the open file table to find the first available slot*/
  for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
    if (!open_files[i].in_use) {
      return &open_files[i];
    }
  }
  return NULL;
}

/* Helper: Returns how many valid records exist inside blockid */
static int get_records_in_block(const HP_info *info, int blockid) {
  /* boundary checks ( 0 is metadata)*/
  if (blockid < 1 || blockid > info->last_block_id) {
    return 0; 
  }
  if (blockid < info->last_block_id) {
    return info->max_records_per_block; /* all intermediate blocks are full */
  }
  return info->last_block_records;
}

HP_ErrorCode HP_CreateFile(const char *fileName) {
  
  int file_descriptor;
  BF_Block  *block0=NULL;

  /*Creation and open of the the file on block level*/
  CALL_BF(BF_CreateFile(fileName));
  CALL_BF(BF_OpenFile(fileName, &file_descriptor));


  /*Binding of the first block for the metadata*/
  BF_Block_Init(&block0); /*Allocating memory for block0*/
  if(BF_AllocateBlock(file_descriptor, block0) != BF_OK){
    BF_Block_Destroy(&block0);  /*Freeing the BF_Block structure if failing*/
    BF_CloseFile(file_descriptor);  /*Closing the open file before returning*/

    return HP_ERROR;
  }

  /*Initialization of HP_info struct*/
  char *data= BF_Block_GetData(block0); /*returning a pointer to the 512 byte of block0*/
  memset(data,0,BF_BLOCK_SIZE); /*setting all the bytes before 512 to 0 so we prevent garbage memory values*/

  HP_info *info=(HP_info *)data;  /*Casting the block memory pointer to a struct pointer, to avoid malloc*/
  strcpy(info->hp_file,"PAPAPAOU"); 
  info->total_records=0;
  info->max_records_per_block=RECORDS_PER_BLOCK;
  info->last_block_id=0;
  info->last_block_records=0;
  info->iter_block_id=1;
  info->iter_slot=-1;


  /*Marking the block as dirty, unpin, destroying it and closing the file*/
  BF_Block_SetDirty(block0);  /*marking the block dirty , so it gets writen to the disk*/
  BF_ErrorCode code = BF_UnpinBlock(block0);  /*Unpinning the block and making sure that there are no errors*/
  BF_Block_Destroy(&block0);
  /*If there is an error, we are making sure there are not any memory leaks*/
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_CloseFile(file_descriptor);
    return HP_ERROR;
  }

  CALL_BF(BF_CloseFile(file_descriptor));/*Closing the file on block level*/


  return HP_OK;
}

HP_ErrorCode HP_OpenFile(const char *fileName, int *fileDesc) {
  /* TODO: ανοίξτε το αρχείο, διαβάστε τα μεταδεδομένα από το πρώτο μπλοκ και
   * ελέγξτε ότι πρόκειται όντως για αρχείο σωρού
   */
  /*Checking for invalid pointers*/
  if (fileName == NULL || fileDesc == NULL) {
    return HP_ERROR;
  }

  /*Finding an open slot at RAM open file table*/
  OpenFileSlot *slot=allocate_open_slot();
  if(slot==NULL){
    return HP_ERROR;  /*Returning error , if  there is not an open slot in ram*/
  }


  /*Opening the file on block level and returning its file descriptor*/
  CALL_BF(BF_OpenFile(fileName, fileDesc));

  /*Initialization of struct and reading the block*/
  BF_Block *block0=NULL;
  BF_Block_Init(&block0); /*Allocating memory for the BF-Block structure*/

  /*If we cant access the metadata we are freeing the BF_Block structure and closing the file*/
  if(BF_GetBlock(*fileDesc, 0, block0)!=BF_OK){
    BF_Block_Destroy(&block0);
    BF_CloseFile(*fileDesc);

    return HP_ERROR;
  }

  /*Access to metadata and making sure it is a heap file*/
  char *data=BF_Block_GetData(block0);  /*returning a pointer to the 512 bytes of block0*/
  HP_info *info=(HP_info *)data;  /*Casting the block memory pointer to a struct pointer, to avoid malloc*/


  /*If its not a heap file, we unpin it, destroy the BF_Block structure and closing the file*/
  if(strcmp(info->hp_file, "PAPAPAOU")!=0){
    BF_UnpinBlock(block0);  
    BF_Block_Destroy(&block0);
    BF_CloseFile(*fileDesc);

    return HP_ERROR;
  }

  /*Initialization of iterator*/
  info->iter_block_id=1;  /*setting it to 1 because the iterator starts scanning from block1*/
  info->iter_slot=-1; /*setting it to -1 so it starts reading from 0*/

  BF_Block_SetDirty(block0);  /*Marking block0 because we change the values above*/

  /*Register to the active slot and block0 stays is pinned at the memory*/
  slot->in_use=1;
  slot->fileDesc= *fileDesc;
  slot->block0=block0;
  slot->info=info;

  
  return HP_OK;
}

HP_ErrorCode HP_CloseFile(int fileDesc) {
  /* TODO: γράψτε στον δίσκο ό,τι εκκρεμεί και κλείστε το αρχείο */
  
  /*Finding the active slot on open file table*/
  OpenFileSlot *slot=get_open_slot(fileDesc);
  if(slot==NULL){
    return HP_ERROR;  /*If we didnt find the file descriptor we terminate with error*/
  }

  /*Marking as dirty, unpin and destroying block0*/
  BF_Block_SetDirty(slot->block0);  /*Making sure all the metadata and iterator values are saved*/
  BF_ErrorCode code = BF_UnpinBlock(slot->block0);  /*Unpinning block0 because we didnt do so at HP_CloseFile*/
  BF_Block_Destroy(&slot->block0);


  slot->in_use=0;
  slot->fileDesc=-1;
  slot->block0=NULL;
  slot->info=NULL;

  /*Checking if there was an error unpinning*/
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_CloseFile(fileDesc); /*Trying to close the file at bf level even if the unpin failed*/
    return HP_ERROR;
  }


  /*Closing the file on BF level*/
  CALL_BF(BF_CloseFile(fileDesc));
  
  return HP_OK;
}

HP_ErrorCode HP_InsertEntry(int fileDesc, Record record) {
  /* TODO: βρείτε ή δεσμεύστε το κατάλληλο μπλοκ και αντιγράψτε εκεί την
     εγγραφή με την blockSetRecord. Μην ξεχάσετε να ενημερώσετε τα
     μεταδεδομένα του αρχείου. */

    /*Finding the open file in RAM*/
  OpenFileSlot *slot = get_open_slot(fileDesc);
  if(slot==NULL || slot->info==NULL){
    return HP_ERROR;  /*Returning error because either the file descriptor was not found or the metadata havent been initialized*/
  }

  HP_info *info=slot->info;
  BF_Block *data_block=NULL;
  BF_Block_Init(&data_block); /*Allocating memory for handling the data block*/

  /*Checking if we need a new block. If not we write on the last one*/
  if(info->last_block_id==0 || info->last_block_records==info->max_records_per_block){

      /*If the file is empty or the last block is full*/
      if (hp_bf_allocate_block(fileDesc, data_block) != BF_OK) {
        BF_Block_Destroy(&data_block);
        return HP_ERROR;
      }

      char *data = BF_Block_GetData(data_block);
      memset(data, 0, BF_BLOCK_SIZE);


      /*Coping the record into slot 0 of the data block*/
      if(blockSetRecord(data_block, 0, record)!=0){
        BF_UnpinBlock(data_block);
        BF_Block_Destroy(&data_block);

        return HP_ERROR;
      }

      /*Updating metadata*/
      info->last_block_id++;
      info->last_block_records=1;

      /*Storing the count at offset 456 of data block*/
      int count=1;
      memcpy(data+(RECORDS_PER_BLOCK * sizeof(Record)), &count, sizeof(int));
  }else{

    /*If there is space on the last block*/
    /*Getting from the disk to the ram*/
    if(BF_GetBlock(fileDesc, info->last_block_id, data_block)!=BF_OK){
      BF_Block_Destroy(&data_block);

      return HP_ERROR;
    }

    /*Copying the record to the available slot*/
    if(blockSetRecord(data_block, info->last_block_records, record)!=0){
      BF_UnpinBlock(data_block);
      BF_Block_Destroy(&data_block);

      return HP_ERROR;
    }

    info->last_block_records++; /*Updating the count for the last block record*/

    /*Updating the count of offset 456 of the datablock*/
    char *data=BF_Block_GetData(data_block);
    *(int *)(data+456)=info->last_block_records;

  }


  /*Updating total recors and releasing the datablock*/
  info->total_records++;

  BF_Block_SetDirty(data_block);
  BF_ErrorCode code = BF_UnpinBlock(data_block);
  BF_Block_Destroy(&data_block);
  if (code != BF_OK) {
    BF_PrintError(code);
    return HP_ERROR;
  }

  /*Marking block 0 as dirty because its metadata have changed*/
  BF_Block_SetDirty(slot->block0);


  return HP_OK;
}

HP_ErrorCode HP_PrintAllEntries(int fileDesc, char *fieldName, void *value) {
  /* TODO: διατρέξτε τα μπλοκ του αρχείου και εκτυπώστε τις εγγραφές που στο
     πεδίο fieldName έχουν τιμή value. Αν value == NULL, εκτυπώστε τις όλες. */
    OpenFileSlot *slot = get_open_slot(fileDesc);
     
    /* validate the filedesc call*/
    if ( slot == NULL || slot->info == NULL){
      return HP_ERROR;
    }

    /* validate the filter field name and value*/
    if(value != NULL){
      if (fieldName == NULL){
        return HP_ERROR;
      }

      /* verify fieldname matches valid record fields*/
      if ( strcmp(fieldName, "id") != 0 && strcmp(fieldName, "firstname") != 0 && strcmp(fieldName, "lastname") != 0 && strcmp(fieldName, "postcode") != 0 && strcmp(fieldName, "city") != 0){
        return HP_ERROR;
      }
    }


    /* Handle empty files*/
    if(slot->info->last_block_id == 0 || slot->info->total_records == 0){
      return HP_OK;
    }

    /* initialize the block */
    BF_Block *block = NULL;
    BF_Block_Init(&block);

    /* iterate through all data blocks ( skiping metadata block (block0))*/
    for( int i = 1; i <= slot->info->last_block_id; i++){
      /* pin the current block*/
      int valid_record_num = get_records_in_block(slot->info, i);
      BF_ErrorCode code = BF_GetBlock(fileDesc, i, block);
      if (code != BF_OK){
        BF_PrintError(code);

        /*if bf_getblock fails free the allcoated handle(the block was never pinned)*/
        BF_Block_Destroy(&block);
        return HP_ERROR;
      }

      /* scan slots inside the block*/
      for( int j = 0; j < valid_record_num; j++){
        Record rec;
        if (blockGetRecord(block, j, &rec) != 0) {
          BF_UnpinBlock(block);
          BF_Block_Destroy(&block);
          return HP_ERROR;
        }

        /* compare the fields ( by data type)*/
        int match = 0;
        if ( value == NULL){
          match = 1;
        }else if(strcmp(fieldName, "id") == 0){
          match = (rec.id == *(int *)value);
        }else if(strcmp(fieldName, "postcode") == 0){
          match = (rec.postcode == *(int*)value);
        }else if(strcmp(fieldName, "firstname") == 0){
          match = (strcmp(rec.firstname, (const char*)value) == 0);
        }else if (strcmp(fieldName, "lastname") == 0){
          match = (strcmp(rec.lastname, (const char*)value) == 0);
        }else if(strcmp(fieldName, "city") == 0){
          match = (strcmp(rec.city, (const char *)value)== 0);
        }

        if(match){
          printRecord(rec);
        }
      }

      /* before moving on unpin the block*/
      code = BF_UnpinBlock(block);
      if(code != BF_OK) {
        BF_PrintError(code);
        BF_Block_Destroy(&block);
        return HP_ERROR;
      }
    }

    BF_Block_Destroy(&block);
    return HP_OK;

}

HP_ErrorCode HP_GetEntry(int fileDesc, int blockid, int position, Record *record) {

  /*check if the provided record is valid to avoid segmentation faults*/
  if ( record == NULL){
    return HP_ERROR;
  }

  /* zero the *record to guarantee that even if the record is 
   * printed it wont display leftove stack garbage
   */
  memset(record, 0, sizeof(Record));

  /* check slot, slot.info are valid to verify filedesc belongs to an open
   * heap file and the meta data pointer was properly initialized
   */
  OpenFileSlot *slot = get_open_slot(fileDesc);
  if ( slot == NULL || slot->info == NULL){
    return HP_ERROR;
  }


  /*
   * check for invalid block ids(rejects block0, negative ids and ids past the last block id)
   * prevent reading uninitialized bytes from an empty slot at the end of last_block_id
   */
  int valid_records_num = get_records_in_block(slot->info, blockid);/*total valid records in blockid*/
  if ( valid_records_num == 0 || position < 0 || position >= valid_records_num){
    
    return HP_ERROR;
  }

  /* create a pointer to pass into bf block init*/
  BF_Block *block = NULL;

  /*initialize the block*/
  BF_Block_Init(&block);

  /*fetch the block into memory*/
  BF_ErrorCode code = BF_GetBlock(fileDesc, blockid, block);
  if (code != BF_OK){
    BF_PrintError(code);

    /*if bf_getblock fails free the allcoated handle(the block was never pinned)*/
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  /*copy the record from the pinned block into record pointer*/
  int ret_value = blockGetRecord(block, position, record);
  /*if blockGetRecord fails*/
  if ( ret_value != 0){
    /*unpin block */
    BF_UnpinBlock(block);

    /*destroy block*/
    BF_Block_Destroy(&block);

    /*return a valid error*/
    return HP_ERROR;
  }

  code = BF_UnpinBlock(block);
  if (code != BF_OK){
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  BF_Block_Destroy(&block);

  return HP_OK;
}

HP_ErrorCode HP_GetNextRecordWithID(int fileDesc, Record *record, void *value) {
  /* TODO: υλοποιήστε τον iterator. Η κατάσταση του (πού σταμάτησε η
    προηγούμενη κλήση) πρέπει να επιβιώνει ανάμεσα στις κλήσεις. 
  */
  
  /* check for valid input */
  if ( record == NULL || value == NULL){
    return HP_ERROR;
  }
  
  OpenFileSlot *slot = get_open_slot(fileDesc);

  /* check if get_open_slot succeded*/
  if( slot == NULL || slot->info == NULL){
    return HP_ERROR;
  }

  /* dereference the desired id*/
  int id = *(int *)value;

  /* Check for empty file or exhausted cursor */
  if (slot->info->last_block_id == 0 || slot->info->total_records == 0 ||
      slot->info->iter_block_id > slot->info->last_block_id) {
    slot->info->iter_block_id = 1;
    slot->info->iter_slot = -1;
    BF_Block_SetDirty(slot->block0);
    return HP_EOF;
  }

  /* --scan blocks---*/
  
  /*initialize block*/
  BF_Block *block = NULL;
  BF_Block_Init(&block);

  /* iterate through the blocks*/
  for ( int i = slot->info->iter_block_id; i <= slot->info->last_block_id; i++){
    /* calculate valid records in the current block*/
    int valid_records_num = get_records_in_block(slot->info, i);

    /* determine the starting slot*/
    int start = (i == slot->info->iter_block_id) ? (slot->info->iter_slot + 1) : 0;

    /* check our current point in the block i*/
    if ( start >= valid_records_num){
      /* all valid slots checked*/
      continue;
    }

    /* pin current block*/
    BF_ErrorCode code = BF_GetBlock(fileDesc, i, block);
    if( code != BF_OK){
      BF_PrintError(code);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }

    /* loop through the remaining slots*/
    for(int j = start; j< valid_records_num; j++){
      /* read the record*/
      Record rec;
      if(blockGetRecord(block, j, &rec) != 0){
        BF_UnpinBlock(block);
        BF_Block_Destroy(&block);
        return HP_ERROR;
      }

      /* check the 2 ids*/
      if(rec.id == id){
        /* found, copy the record to the caller*/
        *record = rec;

        /* save the position in block0(metadata)*/
        slot->info->iter_block_id = i;
        slot->info->iter_slot = j;

        /* mark as dirty so the cursor can be written back*/
        BF_Block_SetDirty(slot->block0);

        code = BF_UnpinBlock(block);
        if (code != BF_OK) {
          BF_PrintError(code);
          BF_Block_Destroy(&block);
          return HP_ERROR;
        }
        BF_Block_Destroy(&block);

        return HP_OK;
      }

    }

    /* if no matches where found unpin the block and continue*/
    code = BF_UnpinBlock(block);
    if (code != BF_OK) {
      BF_PrintError(code);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }
  }

  /* ---handle EOF----*/

  slot->info->iter_block_id = 1;
  slot->info->iter_slot = -1;
  BF_Block_SetDirty(slot->block0);
  BF_Block_Destroy(&block);
  
  return HP_EOF;
}



static BF_ErrorCode hp_bf_get_block(int fd, int block_num, BF_Block *block){
  BF_ErrorCode code=BF_GetBlock(fd, block_num, block);

  if(code==BF_OK){
    total_ios++;
  }

  return code;
}


static BF_ErrorCode hp_bf_allocate_block(int fd, BF_Block *block){
  BF_ErrorCode code=BF_AllocateBlock(fd, block);

  if(code==BF_OK){
    total_ios++;
  }

  return code;
}


static int record_matches_predicate(const Record *rec, int attr_id, int op, const void *value){
  if(rec==NULL || value==NULL){
    return 0;
  }

  int cmp=0;

  if(attr_id==ISAM_ATTR_ID || attr_id==ISAM_ATTR_POSTCODE){
    int lhs=(attr_id==ISAM_ATTR_ID) ? rec->id : rec->postcode;
    int rhs=0;
    memcpy(&rhs, value, sizeof(int));

    if (lhs<rhs) {
      cmp= -1;
    }else if(lhs > rhs){
      cmp= 1;
    }else{
      cmp=0;
    }

  }else if(attr_id==ISAM_ATTR_FIRSTNAME){
    cmp=strncmp(rec->firstname, (const char *)value, sizeof(rec->firstname));
  }else if(attr_id==ISAM_ATTR_LASTNAME){
    cmp = strncmp(rec->lastname, (const char *)value, sizeof(rec->lastname));
  }else if(attr_id==ISAM_ATTR_CITY){
    cmp = strncmp(rec->city, (const char *)value, sizeof(rec->city));
  }else{
    return 0;
  }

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


static const void *record_attr_ptr(const Record *rec, int attr_id) {
  if(rec==NULL){
    return NULL;
  }

  if(attr_id==ISAM_ATTR_ID){
    return &rec->id;
  }
  if(attr_id==ISAM_ATTR_FIRSTNAME){
    return rec->firstname;
  }
  if(attr_id==ISAM_ATTR_LASTNAME){
    return rec->lastname;
  }
  if(attr_id==ISAM_ATTR_POSTCODE){
    return &rec->postcode;
  }
  if(attr_id==ISAM_ATTR_CITY){
    return rec->city;
  }

  return NULL;
}



HP_ErrorCode HP_GetBlockCount(int fileDesc, int *num_blocks){
  if(num_blocks == NULL){
    return HP_ERROR;
  }

  OpenFileSlot *slot=get_open_slot(fileDesc);

  if(slot==NULL || slot->info==NULL){
    return HP_ERROR;
  }

  *num_blocks=slot->info->last_block_id;
  return HP_OK;
}

HP_ErrorCode HP_ScanBlock(int fileDesc, int blockid, int attr_id, int op, const void *value, int count_only, int *match_count){
  OpenFileSlot *slot=get_open_slot(fileDesc);

  if(slot==NULL || slot->info==NULL || value==NULL){
    return HP_ERROR;
  }
  if(attr_id<ISAM_ATTR_ID || attr_id>ISAM_ATTR_CITY){
    return HP_ERROR;
  }
  if(op!=EQUAL && op!=LESS_THAN && op!=GREATER_THAN){
    return HP_ERROR;
  }

  int valid_records_num=get_records_in_block(slot->info, blockid);
  if(valid_records_num==0){
    return HP_ERROR;
  }

  BF_Block *block=NULL;
  BF_Block_Init(&block);

  BF_ErrorCode code=hp_bf_get_block(fileDesc, blockid, block);

  if(code!=BF_OK){
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  for(int j=0; j<valid_records_num; j++){
    Record rec;
    if(blockGetRecord(block, j, &rec)!=0){
      BF_UnpinBlock(block);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }

    if(record_matches_predicate(&rec, attr_id, op, value)){
      if(!count_only){
        printRecord(rec);
      }

      if(match_count!=NULL){
        (*match_count)++;
      }
    }
  }

  code=BF_UnpinBlock(block);
  if(code!=BF_OK){
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  BF_Block_Destroy(&block);
  return HP_OK;
}



HP_ErrorCode HP_SeqScan(int fileDesc, int attr_id, int op, const void *value, int count_only) {
  OpenFileSlot *slot=get_open_slot(fileDesc);
  if(slot==NULL || slot->info==NULL || value==NULL){
    return HP_ERROR;
  }

  int matches=0;
  for(int b=1; b<=slot->info->last_block_id; b++){
    if(HP_ScanBlock(fileDesc, b, attr_id, op, value, count_only, &matches) != HP_OK){
      return HP_ERROR;
    }
  }

  if(count_only){
    printf("%d\n", matches);
  }
  return HP_OK;
}

HP_ErrorCode HP_BuildIndexFromHeap(int hp_fd, int isam_fd, int attr_id) {
  OpenFileSlot *slot=get_open_slot(hp_fd);
  if(slot==NULL || slot->info==NULL){
    return HP_ERROR;
  }
  if(attr_id<ISAM_ATTR_ID || attr_id>ISAM_ATTR_CITY){
    return HP_ERROR;
  }

  BF_Block *block=NULL;
  BF_Block_Init(&block);

  for(int b=1; b<=slot->info->last_block_id; b++){
    int valid_records_num=get_records_in_block(slot->info, b);
    BF_ErrorCode code=hp_bf_get_block(hp_fd, b, block);

    if(code != BF_OK){
      BF_PrintError(code);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }

    for(int j=0; j<valid_records_num; j++){
      Record rec;

      if(blockGetRecord(block, j, &rec)!=0){
        BF_UnpinBlock(block);
        BF_Block_Destroy(&block);
        return HP_ERROR;
      }

      const void *key_ptr=record_attr_ptr(&rec, attr_id);
      int block_id=b;
      if(key_ptr==NULL || ISAM_InsertEntry(isam_fd, (void *)key_ptr, &block_id)!=ISAM_OK){
        BF_UnpinBlock(block);
        BF_Block_Destroy(&block);
        return HP_ERROR;
      }
    }

    code=BF_UnpinBlock(block);
    if(code!=BF_OK){
      BF_PrintError(code);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }
  }

  BF_Block_Destroy(&block);
  return HP_OK;
}