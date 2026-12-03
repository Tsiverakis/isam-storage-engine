Q#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bf.h"
#include "hp_file.h"
#include "record.h"

/* Τα αρχεία βάσης δημιουργούνται στον κατάλογο DBs/ του project */
#define DB_FILE "DBs/myheap.db"

/*
 * O driver της ασκησης.
 *
 * Το εκτελέσιμο πρέπει να διαβάζει τις εγγραφές που αποθηκεύει από ένα αρχείο
 * κειμένου, το οποίο υποδεικνύεται με τη σημαία -i:
 *
 *     ./bin/myheap -i inputs/records.txt
 *
 * Κάθε γραμμή του αρχείου περιέχει μία εγγραφή, με τα πεδία χωρισμένα με κενά
 * και στη σειρά που έχουν στη δομή Record:
 *
 *     id firstname lastname postcode city
 *     151 Dimitra Stasinou 12376 Ioannina
 *
 * Ο driver θα πρέπει να δημιουργεί το αρχείο σωρού, να εισάγει σε αυτό τις
 * εγγραφές του αρχείου εισόδου, και να επιδεικνύει τη λειτουργία των
 * συναρτήσεων του API.
 */

int main(int argc, char *argv[]) {
  
  /*validate the input is correct*/
  if (argc != 3 || strcmp(argv[1], "-i") != 0){
    return EXIT_FAILURE;
  }

  const char *path = argv[2];

  /* open the input file*/
  FILE *file = fopen(path, "r");

  /* check if the input file opened successfully*/
  if(file == NULL){
    return EXIT_FAILURE;
  }

  /* initialize the 250 block buffer pool*/
  if(BF_Init(LRU)!= BF_OK){
    fclose(file);
    return EXIT_FAILURE;
  }

  /* remove left ove data  ( ensures repeatable runs)*/
  remove(DB_FILE);

  /* create and open the file*/
  if(HP_CreateFile(DB_FILE) !=  HP_OK){
    fprintf(stderr, "HP_CreateFile failed\n");
    fclose(file);
    BF_Close();
    return EXIT_FAILURE;
  }

  int desc = -1;
  if(HP_OpenFile(DB_FILE, &desc) != HP_OK){
    fprintf(stderr, "HP_OpenFile failed\n");
    fclose(file);
    BF_Close();
    return EXIT_FAILURE;
  }

  Record rec;

  /* zero out rec so stack garbage doesnt get leaked into fixed size*/
  memset(&rec, 0, sizeof(Record));

  int inserted_records = 0;
  int id = -1;
  char sample[sizeof(rec.city)] = {0};

  /*Use widthbounded format specifiers matching the input, read the file line by line*/
  while (fscanf(file, "%d %24s %19s %d %19s", &rec.id, rec.firstname, rec.lastname, &rec.postcode, rec.city) == 5) {
    
    /* store id, city value from the first record to use them later in testing*/
    if( inserted_records == 0){
      id = rec.id;
      strcpy(sample, rec.city);
    }
    
    /* pass the record to the database to insert it inot the heap file*/
    if (HP_InsertEntry(desc, rec) != HP_OK) {
      fprintf(stderr, "HP_InsertEntry failed at record %d\n", inserted_records);
      fclose(file);
      HP_CloseFile(desc);
      BF_Close();
      return EXIT_FAILURE;
    }
    inserted_records++;

    /* reset the memory of record*/
    memset(&rec, 0, sizeof(Record));
  }
  fclose(file);

  /*---tests---*/

  printf("\n\ntesting HP_GetEntry...\n\n");

  if( inserted_records > 0 && HP_GetEntry(desc, 1, 0, &rec) == HP_OK ){
    printRecord(rec);
  }

  if (HP_GetEntry(desc, 0, 0, &rec) == HP_ERROR &&
      HP_GetEntry(desc, 1, -1, &rec) == HP_ERROR &&
      HP_GetEntry(desc, 1, 99, &rec) == HP_ERROR) {
    printf("\n\nBoundary checks (Block 0, negative slot, out-of-bounds slot) passed.\n\n");
  }
  
  printf("\n\ntest HP_PrintAllEntries (all records)...\n\n");
  HP_PrintAllEntries(desc, NULL, NULL);

  if (inserted_records > 0) {
    printf("\n\ntesting HP_PrintAllEntries (city = %s)\n\n", sample);
    HP_PrintAllEntries(desc, "city", sample);

    printf("\n\ntesting HP_printAllEntries for id = %d)\n\n", id);
    HP_PrintAllEntries(desc, "id", &id);

    printf("\n\ntesting HP_GetNextrecrodWithID for id = %d\n\n", id);
    HP_ErrorCode code;
    while ((code = HP_GetNextRecordWithID(desc, &rec, &id)) == HP_OK){
      printRecord(rec);
    }

    if(code == HP_EOF){
      printf("\n\nReached EOF successfuly\n\n");
    }
  }

  if(HP_CloseFile(desc) != HP_OK){
    fprintf(stderr, "\n\nHP_closeFile failed\n\n");
    BF_Close();
    return EXIT_FAILURE;
  }

  BF_Close();
  return EXIT_SUCCESS;






  return EXIT_SUCCESS;
}
