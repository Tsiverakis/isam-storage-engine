#ifndef HP_FILE_H
#define HP_FILE_H
#include "bf.h"
#include "record.h"
#include <stdio.h>
#include <string.h>
#include "block_records.h"
#define HP_MAGIC "HEAP_FILE_V1"

/* Κωδικοί επιστροφής των συναρτήσεων του επιπέδου σωρού */
typedef enum HP_ErrorCode {
    HP_OK,
    HP_ERROR,
    HP_EOF
} HP_ErrorCode;

/*
 * Η δομή HP_info κρατάει τα μεταδεδομένα ενός αρχείου σωρού.
 *
 * Τον σχεδιασμό της τον κάνετε εσείς. Πληροφορίες που μπορεί να χρειαστεί να
 * περιλάβετε είναι το id του τελευταίου μπλοκ του αρχείου, το μέγιστο πλήθος
 * εγγραφών ανά μπλοκ, και ό,τι άλλο κρίνετε απαραίτητο - για παράδειγμα για τη
 * διαχείριση του iterator της HP_GetNextRecordWithID.
 */ 
typedef struct HP_info {

    char hp_file[16];            /* Identifies the file as a valid Heap File */
    int total_records;           /* Total records across the entire heap file */
    int max_records_per_block;   /* Initialized to RECORDS_PER_BLOCK (6) */
    int last_block_id;           /* 0 when empty (only Block 0 exists), >= 1 with data */
    int last_block_records;      /* Number of valid records in last_block_id (0 to 6) */

    /* Iterator state for HP_GetNextRecordWithID */
    int iter_block_id;           /* Current block being scanned (starts at 1) */
    int iter_slot;               /* Last returned slot in iter_block_id (starts at -1) */
       
} HP_info;

/* Δημιουργεί και αρχικοποιεί ένα άδειο αρχείο σωρού με όνομα fileName. Αν το
   αρχείο υπάρχει ήδη, επιστρέφεται κωδικός λάθους. */
HP_ErrorCode HP_CreateFile(
    const char *fileName        /* όνομα αρχείου */);

/* Ανοίγει το αρχείο fileName και διαβάζει από το πρώτο μπλοκ τα
   metadata του αρχείου σωρού. Επιστρέφει στη fileDesc τον αναγνωριστικό
   αριθμό ανοίγματος, όπως τον έδωσε το επίπεδο μπλοκ. Αν το αρχείο δεν είναι
   αρχείο σωρού, θεωρείται περίπτωση σφάλματος. */
HP_ErrorCode HP_OpenFile(
    const char *fileName,       /* όνομα αρχείου */
    int *fileDesc               /* αναγνωριστικός αριθμός ανοίγματος */);

/* Κλείνει το αρχείο που προσδιορίζεται από τον fileDesc. */
HP_ErrorCode HP_CloseFile(
    int fileDesc                /* αναγνωριστικός αριθμός ανοίγματος */);

/* Εισάγει την εγγραφή record στο τέλος του αρχείου σωρού, μετά την τρέχουσα
   τελευταία εγγραφή. */
HP_ErrorCode HP_InsertEntry(
    int fileDesc,               /* αναγνωριστικός αριθμός ανοίγματος */
    Record record               /* η εγγραφή προς εισαγωγή */);

/* Εκτυπώνει όλες τις εγγραφές που στο πεδίο fieldName έχουν τιμή value. Το
   fieldName είναι ένα από τα πεδία που εμφανίζονται στο record.h. Αν το value
   είναι NULL, εκτυπώνονται όλες οι εγγραφές του αρχείου. */
HP_ErrorCode HP_PrintAllEntries(
    int fileDesc,               /* αναγνωριστικός αριθμός ανοίγματος */
    char *fieldName,            /* όνομα πεδίου αναζήτησης */
    void *value                 /* τιμή του πεδίου */);

/* Επιστρέφει στη record την εγγραφή που βρίσκεται στη θέση position του μπλοκ
   blockid. Αν δεν υπάρχει εγγραφή σε αυτή τη θέση, επιστρέφεται HP_ERROR. */
HP_ErrorCode HP_GetEntry(
    int fileDesc,               /* αναγνωριστικός αριθμός ανοίγματος */
    int blockid,                /* αριθμός μπλοκ */
    int position,               /* θέση της εγγραφής μέσα στο μπλοκ */
    Record *record              /* η εγγραφή που επιστρέφεται */);

/* Επιστρέφει στη record την επόμενη εγγραφή που στο πεδίο id έχει τιμή value.
   Όταν δεν υπάρχει άλλη εγγραφή, επιστρέφεται HP_ERROR. Απαιτεί κάποια μορφή
   iterator, του οποίου η κατάσταση πρέπει να είναι διαθέσιμη στα μετα-δεδομένα
   του επιπέδου HP_. Ο σχεδιασμός του μηχανισμού είναι δικός σας. */
HP_ErrorCode HP_GetNextRecordWithID(
    int fileDesc,               /* αναγνωριστικός αριθμός ανοίγματος */
    Record *record,             /* η εγγραφή που επιστρέφεται */
    void *value                 /* η τιμή του id που αναζητείται */);




/* Επιστρέφει στο *num_blocks τον αριθμό των data blocks του heap file (0 αν κενό). */
HP_ErrorCode HP_GetBlockCount(int fileDesc, int *num_blocks);

/* Καρφιτσώνει 1 φορά το blockid, ελέγχει τις έγκυρες εγγραφές του για (attr_id, op, value),
   εκτυπώνει όσες ταιριάζουν εκτός αν count_only != 0, και προσθέτει στο *match_count. */
HP_ErrorCode HP_ScanBlock(int fileDesc, int blockid, int attr_id, int op, const void *value, int count_only, int *match_count);

/* Σαρώνει σειριακά τα blocks 1..last_block_id καλώντας HP_ScanBlock. */
HP_ErrorCode HP_SeqScan(int fileDesc, int attr_id, int op, const void *value, int count_only);

/* Διαβάζει σειριακά το heap file (1 pin ανά block) και γεμίζει τον δείκτη isam_fd. */
HP_ErrorCode HP_BuildIndexFromHeap(int hp_fd, int isam_fd, int attr_id);


#endif  // HP_FILE_H
