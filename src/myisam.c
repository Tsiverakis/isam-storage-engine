#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "bf.h"
#include "hp_file.h"
#include "isam.h"
#include "record.h"

#define MAX_PATH_LENGTH 512


static int is_valid_op(int op){
  return op == EQUAL || op == LESS_THAN || op == GREATER_THAN;
}


/* Επιστρέφει το μήκος του πεδίου που αντιστοιχεί στο attr_id*/
static int attr_len_from_id(int attr_id){
    if(attr_id==ISAM_ATTR_ID || attr_id==ISAM_ATTR_POSTCODE){
        return (int)sizeof(int);
    }
    if(attr_id==ISAM_ATTR_FIRSTNAME){
        return 25;
    }
    if(attr_id==ISAM_ATTR_LASTNAME || attr_id==ISAM_ATTR_CITY){
        return 20;
    }

    return -1;
}


/* Επιστρέφει το συμβολικό όνομα του attribute*/
static const char *attr_name_from_id(int attr_id) {
    if(attr_id==ISAM_ATTR_ID){
        return "id";   
    }
    if(attr_id==ISAM_ATTR_FIRSTNAME){
        return "firstname";
    }
    if(attr_id==ISAM_ATTR_LASTNAME){
        return "lastname";
    }
    if(attr_id==ISAM_ATTR_POSTCODE){
        return "postcode";
    }
    if(attr_id==ISAM_ATTR_CITY){
        return "city";
    }
    return NULL;
}


/* Εντοπίζει το attr_id από το όνομα του αρχείου δείκτη*/
static int infer_attr_id_from_index_name(const char *idx_name){
    if(idx_name==NULL){
        return -1;
    }
    if(strstr(idx_name, "-firstname.isam")!=NULL){
        return ISAM_ATTR_FIRSTNAME;
    }
    if(strstr(idx_name, "-lastname.isam")!=NULL){
        return ISAM_ATTR_LASTNAME;
    }
    if(strstr(idx_name, "-postcode.isam")!=NULL){
        return ISAM_ATTR_POSTCODE;
    }
    if(strstr(idx_name, "-city.isam")!=NULL){
        return ISAM_ATTR_CITY;
    }
    if(strstr(idx_name, "-id.isam")!=NULL){
        return ISAM_ATTR_ID;
    }

    return -1;
}


/* Μετατρέπει την τιμή αναζήτησης από string στη σωστή εσωτερική μορφή*/
static int parse_query_value(int attr_id, const char *raw_val, void *out_buf, size_t buf_size, const void **out_ptr){
    if(raw_val==NULL || out_buf==NULL || out_ptr==NULL){
        return 0;
    }
    memset(out_buf, 0, buf_size);

    if(attr_id==ISAM_ATTR_ID || attr_id==ISAM_ATTR_POSTCODE){
        char *endptr=NULL;
        long parsed=strtol(raw_val, &endptr, 10);
        
        if(endptr==raw_val || *endptr!='\0'){
            return 0;
        }

        int val_int=(int)parsed;
        memcpy(out_buf, &val_int, sizeof(int));
        *out_ptr=out_buf;

        return 1;
    }

    int len=attr_len_from_id(attr_id);
    if(len<=0 || (size_t)len>buf_size){
        return 0;
    }

    strncpy((char *)out_buf, raw_val, (size_t)len);
    *out_ptr=out_buf;

    return 1;
}


/* Επιστρέφει δείκτη προς το πεδίο της εγγραφής rec που αντιστοιχεί στο attr_id*/
static const void *record_field_ptr(const Record *rec, int attr_id){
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


/* Mode 1 (-i inputfile.txt -r relationname [-a attr])*/
/*Δημιουργεί το heap file και το ISAM index file, εισάγει όλες τις εγγραφές από το αρχείο κειμένου και ταξινομεί τον δείκτη με ISAM_SortAscending. */
static int run_create_mode(const char *input_path, const char *rel_name, int attr_id){
    const char *attr_name = attr_name_from_id(attr_id);
    int attr_len=attr_len_from_id(attr_id);
    if(attr_name==NULL || attr_len<=0){
        return 1;
    }

    FILE *fp=fopen(input_path, "r");
    if(fp==NULL){
        perror("fopen");
        return 1;
    }

    char idx_name[MAX_PATH_LENGTH];
    snprintf(idx_name, sizeof(idx_name), "%s-%s.isam", rel_name, attr_name);

    /* Ξεκινάμε από καθαρά αρχεία αν υπήρχαν παλαιότερα με το ίδιο όνομα. */
    remove(rel_name);
    remove(idx_name);

    if(HP_CreateFile(rel_name)!=HP_OK || ISAM_CreateIndex(rel_name, attr_name, attr_len)!=ISAM_OK){
        fclose(fp);
        return 1;
    }

    int hp_fd=-1;
    int isam_fd=-1;
    if(HP_OpenFile(rel_name, &hp_fd)!=HP_OK || ISAM_OpenIndexFile(idx_name, &isam_fd)!=ISAM_OK) {
        if (hp_fd>=0){
            HP_CloseFile(hp_fd);
        }
        fclose(fp);
        return 1;
    }

    Record rec;
    memset(&rec, 0, sizeof(Record));

    /* Διαβάζουμε μία εγγραφή ανά γραμμή και την εισάγουμε τόσο στο heap όσο και στο ISAM. */
    while(fscanf(fp, "%d %24s %19s %d %19s", &rec.id, rec.firstname, rec.lastname, &rec.postcode, rec.city)==5){
        if(HP_InsertEntry(hp_fd, rec) != HP_OK){
            ISAM_CloseIndexFile(isam_fd);
            HP_CloseFile(hp_fd);
            fclose(fp);
            return 1;
        }

        int num_blocks=0;
        if(HP_GetBlockCount(hp_fd, &num_blocks)!=HP_OK || num_blocks<=0){
            ISAM_CloseIndexFile(isam_fd);
            HP_CloseFile(hp_fd);
            fclose(fp);
            return 1;
        }

        const void *key_ptr=record_field_ptr(&rec, attr_id);
        int bid=num_blocks;
        if(ISAM_InsertEntry(isam_fd, (void *)key_ptr, &bid) != ISAM_OK){
            ISAM_CloseIndexFile(isam_fd);
            HP_CloseFile(hp_fd);
            fclose(fp);
            return 1;
        }

    memset(&rec, 0, sizeof(Record));
  }

  fclose(fp);

  /* Δημιουργούμε το 2-επίπεδο ταξινομημένο ISAM ευρετήριο. */
  if(ISAM_SortAscending(isam_fd) != ISAM_OK){
    ISAM_PrintError("ISAM_SortAscending");
    ISAM_CloseIndexFile(isam_fd);
    HP_CloseFile(hp_fd);
    return 1;
  }

  ISAM_CloseIndexFile(isam_fd);
  HP_CloseFile(hp_fd);
  return 0;
}


/* Mode 2 (-r relationname [-a attr], χωρίς -i και χωρίς -v)*/
/*Χτίζει νέο ISAM index πάνω σε ήδη υπάρχον heap file relationname. */
static int run_build_index_mode(const char *rel_name, int attr_id){
    const char *attr_name=attr_name_from_id(attr_id);
    int attr_len=attr_len_from_id(attr_id);
    
    if(attr_name==NULL || attr_len<=0){
        return 1;
    }

    char idx_name[MAX_PATH_LENGTH];
    snprintf(idx_name, sizeof(idx_name), "%s-%s.isam", rel_name, attr_name);
    remove(idx_name);

    if(ISAM_CreateIndex(rel_name, attr_name, attr_len) != ISAM_OK){
        ISAM_PrintError("ISAM_CreateIndex");
        return 1;
    }

    int hp_fd=-1;
    int isam_fd=-1;
    if(HP_OpenFile(rel_name, &hp_fd) != HP_OK || ISAM_OpenIndexFile(idx_name, &isam_fd) != ISAM_OK){
        if (hp_fd>=0){
            HP_CloseFile(hp_fd);
        }

        return 1;
    }

    if(HP_BuildIndexFromHeap(hp_fd, isam_fd, attr_id) != HP_OK || ISAM_SortAscending(isam_fd) != ISAM_OK){
        ISAM_PrintError("Build/Sort");
        ISAM_CloseIndexFile(isam_fd);
        HP_CloseFile(hp_fd);
        return 1;
    }

    ISAM_CloseIndexFile(isam_fd);
    HP_CloseFile(hp_fd);
    return 0;
}


/* Mode 3 (-r relationname -x idxfile [-o op] -v value [-y]) */
/* Εκτελεί αναζήτηση μέσω του ISAM index και σαρώνει τα μοναδικά blocks του heap file που επιστρέφει η ISAM_GetNextEntry. */
static int run_index_query_mode(const char *rel_name, const char *idx_name, int op, const char *raw_val, int count_only){
    int attr_id=infer_attr_id_from_index_name(idx_name);
    if(attr_id<0){
        return 1;
    }

    char val_buf[32];
    const void *val_ptr=NULL;
    if(!parse_query_value(attr_id, raw_val, val_buf, sizeof(val_buf), &val_ptr)){
        return 1;
    }

    int hp_fd=-1;
    int isam_fd=-1;
    if(HP_OpenFile(rel_name, &hp_fd) != HP_OK || ISAM_OpenIndexFile(idx_name, &isam_fd) != ISAM_OK){
        if(hp_fd>=0){
            HP_CloseFile(hp_fd);
        }
        return 1;
    }

    int num_blocks=0;
    if(HP_GetBlockCount(hp_fd, &num_blocks)!=HP_OK){
        ISAM_CloseIndexFile(isam_fd);
        HP_CloseFile(hp_fd);
        return 1;
    }

    /* Πίνακας visited μεγέθους num_blocks+1 ώστε να αποφεύγουμε τη διπλή σάρωση του ίδιου block του heap file. */
    int *visited=NULL;
    if(num_blocks>0){
        visited=(int *)calloc((size_t)(num_blocks + 1), sizeof(int));

        if(visited==NULL){
            ISAM_CloseIndexFile(isam_fd);
            HP_CloseFile(hp_fd);
            return 1;
        }
    }

    int matches=0;
    int ret_block_id=-1;
    ISAM_ErrorCode st;

    /* Ζητάμε ένα-ένα τα blockIDs από το ISAM όσο επιστρέφει ISAM_OK */
    while((st = ISAM_GetNextEntry(isam_fd, (void *)val_ptr, op, &ret_block_id)) == ISAM_OK){
        
        if(ret_block_id>=1 && ret_block_id<=num_blocks && visited!=NULL){
            
            /* Αν δεν έχουμε σαρώσει ακόμη αυτό το block του heap file, το μαρκάρουμε και το σαρώνουμε */
            if(!visited[ret_block_id]){
                visited[ret_block_id] = 1;
                
                if(HP_ScanBlock(hp_fd, ret_block_id, attr_id, op, val_ptr, count_only, &matches) != HP_OK){
                    free(visited);
                    ISAM_CloseIndexFile(isam_fd);
                    HP_CloseFile(hp_fd);
                    return 1;
                }
            }
        }
    }

    /* Αν δόθηκε -y, εκτυπώνουμε μόνο το συνολικό πλήθος εγγραφών που ταίριαξαν. */
    if(count_only){
        printf("%d\n", matches);
    }

    free(visited);
    ISAM_CloseIndexFile(isam_fd);
    HP_CloseFile(hp_fd);

    if(st!=ISAM_EOVAL){
        ISAM_PrintError("ISAM_GetNextEntry");
        return 1;
    }

    return 0;
}


/* Mode 4 (-r relationname [-a attr] [-o op] -v value [-y], χωρίς -x)*/
/* Εκτελεί σειριακή σάρωση απευθείας πάνω στο heap file*/
static int run_seq_scan_mode(const char *rel_name, int attr_id, int op, const char *raw_val, int count_only){
    char val_buf[32];
    const void *val_ptr=NULL;
    if(!parse_query_value(attr_id, raw_val, val_buf, sizeof(val_buf), &val_ptr)){
        return 1;
    }

    int hp_fd=-1;
    if(HP_OpenFile(rel_name, &hp_fd)!=HP_OK){
        return 1;
    }

    if(HP_SeqScan(hp_fd, attr_id, op, val_ptr, count_only) != HP_OK){
        HP_CloseFile(hp_fd);
        return 1;
    }

    HP_CloseFile(hp_fd);
    return 0;
}






int main(int argc, char *argv[]){
    const char *input_file=NULL;
    const char *rel_name=NULL;
    const char *idx_name=NULL;
    const char *raw_val=NULL;

    int attr_id=ISAM_ATTR_ID; /* Προεπιλογή: 0 (id) */
    int op=EQUAL;             /* Προεπιλογή: 1 (EQUAL) */
    int count_only=0;

    int opt;
    while((opt=getopt(argc, argv, "i:r:a:x:o:v:y")) != -1){
        
        if(opt=='i'){
            input_file=optarg;
        }else if(opt=='r'){
            rel_name=optarg;
        }else if(opt=='a'){
            attr_id=atoi(optarg);
        }else if(opt=='x'){
            idx_name=optarg;
        }else if(opt=='o'){
            op=atoi(optarg);
        }else if(opt=='v'){
            raw_val=optarg;
        }else if(opt=='y'){
            count_only=1;
        }else{
            return EXIT_FAILURE;
        }
    }

    /* Το -r είναι υποχρεωτικό σε όλες τις λειτουργίες. */
    if(rel_name==NULL || attr_id<ISAM_ATTR_ID || attr_id>ISAM_ATTR_CITY || !is_valid_op(op)){
        return EXIT_FAILURE;
    }

    total_ios=0;

    if(BF_Init(LRU)!=BF_OK){
        return EXIT_FAILURE;
    }

    int rc=0;
    if(input_file!=NULL){
        rc=run_create_mode(input_file, rel_name, attr_id);
    }else if(idx_name!=NULL && raw_val!=NULL){
        rc=run_index_query_mode(rel_name, idx_name, op, raw_val, count_only);
    }else if(raw_val!=NULL){
        rc=run_seq_scan_mode(rel_name, attr_id, op, raw_val, count_only);
    }else{
        rc=run_build_index_mode(rel_name, attr_id);
    }

    /* Κλείνουμε τα επίπεδα ISAM και BF και τυπώνουμε το συνολικό πλήθος I/Os */
    ISAM_Close();
    BF_Close();

    printf(">> Total I/Os: %ld\n", total_ios);

    if(rc!=0){
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}