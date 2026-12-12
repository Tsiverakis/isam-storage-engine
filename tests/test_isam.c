#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bf.h"
#include "isam.h"

/* Βοηθητική συνάρτηση που μετρά πόσα αποτελέσματα επιστρέφει η ISAM_GetNextEntry και επαληθεύει ότι κάθε επιστρεφόμενο blockID είναι έγκυρο. */
static int count_isam_matches(int fd, void *val, int op, int expected_mod){
    int count=0;
    int block_id=-1;
    ISAM_ErrorCode rc;

    while((rc= ISAM_GetNextEntry(fd, val, op, &block_id)) == ISAM_OK){
        if(expected_mod > 0){
        assert(block_id % 1000 == expected_mod);
        }
        count++;
    }
    assert(rc==ISAM_EOVAL);
    return count;
    }

/* Test 1: Ακέραιο πεδίο "id" (500 εγγραφές, διπλότυπα, unsorted -> sorted) */
static void test_int_index(void){
    const char *base_name="DBs/sort_test";
    const char *idx_file="DBs/sort_test-id.isam";
    int fd=-1;

    ISAM_DestroyIndex(idx_file);
    assert(ISAM_CreateIndex(base_name, "id", sizeof(int))==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx_file, &fd)==ISAM_OK);

    /* Εισάγουμε 500 εγγραφές σε ψευδο-τυχαία σειρά. */
    /* Κάθε κλειδί 1..100 εμφανίζεται ακριβώς 5 φορές, με block_id = k + 1000*rep. */
    const int total=500;
    for(int i=0; i<total; i++){
        int key=((i*37) % 100)+1;
        int block_id=key+(i/100) * 1000;
        assert(ISAM_InsertEntry(fd, &key, &block_id)==ISAM_OK);
    }

    /* 1α. Αναζήτηση ΠΡΙΝ την ταξινόμηση (σειριακή σάρωση Level 1) */
    int q_mid=42;
    assert(count_isam_matches(fd, &q_mid, EQUAL, q_mid)==5);

    /* 1β. Εξωτερική ταξινόμηση και δημιουργία Level 2 */
    assert(ISAM_SortAscending(fd)==ISAM_OK);

    /* 1γ. Αναζήτηση ΜΕΤΑ την ταξινόμηση (EQUAL σε min, mid, max, non-existent) */
    int q_min=1;
    int q_max=100;
    int q_none=999;
    assert(count_isam_matches(fd, &q_min, EQUAL, q_min)==5);
    assert(count_isam_matches(fd, &q_mid, EQUAL, q_mid)==5);
    assert(count_isam_matches(fd, &q_max, EQUAL, q_max)==5);
    assert(count_isam_matches(fd, &q_none, EQUAL, -1)==0);

    /* 1δ. Ερωτήματα εύρους (LESS_THAN & GREATER_THAN) */
    int q_lt=4;     /* Κλειδιά 1, 2, 3 -> 3 * 5 = 15 εγγραφές */
    int q_gt = 97;  /* Κλειδιά 98, 99, 100 -> 3 * 5 = 15 εγγραφές */
    assert(count_isam_matches(fd, &q_lt, LESS_THAN, -1)==15);
    assert(count_isam_matches(fd, &q_gt, GREATER_THAN, -1)==15);

    /* 1ε. Διακοπή ενεργής σάρωσης στη μέση και επαναφορά του iterator */
    int dummy_block=-1;
    assert(ISAM_GetNextEntry(fd, &q_gt, GREATER_THAN, &dummy_block)==ISAM_OK);
    assert(count_isam_matches(fd, &q_mid, EQUAL, q_mid)==5);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx_file)==ISAM_OK);
    printf("[PASS] test_int_index (500 entries, duplicates, range queries & iterator reset)\n");
}

/* Test 2: Πεδίο συμβολοσειράς "firstname" (25 bytes -> unaligned 29B slots) */
static void test_string_index(void){
    const char *base_name="DBs/sort_test";
    const char *idx_file="DBs/sort_test-firstname.isam";
    int fd=-1;

    ISAM_DestroyIndex(idx_file);
    assert(ISAM_CreateIndex(base_name, "firstname", ISAM_MAX_KEY_LEN)==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx_file, &fd)==ISAM_OK);

    /* Εισάγουμε 200 εγγραφές σε φθίνουσα σειρά ("User_099" .. "User_000" x2) */
    char key_buf[ISAM_MAX_KEY_LEN];
    for(int i=199; i>=0; i--){
        memset(key_buf, 0, sizeof(key_buf));
        snprintf(key_buf, sizeof(key_buf), "User_%03d", i%100);

        int block_id=i+1;
        assert(ISAM_InsertEntry(fd, key_buf, &block_id)==ISAM_OK);
    }

    assert(ISAM_SortAscending(fd)==ISAM_OK);

    /* EQUAL για "User_050" -> 2 εγγραφές */
    memset(key_buf, 0, sizeof(key_buf));
    snprintf(key_buf, sizeof(key_buf), "User_050");
    assert(count_isam_matches(fd, key_buf, EQUAL, -1)==2);

    /* LESS_THAN για "User_005" ("User_000".."User_004") -> 5 * 2 = 10 εγγραφές */
    memset(key_buf, 0, sizeof(key_buf));
    snprintf(key_buf, sizeof(key_buf), "User_005");
    assert(count_isam_matches(fd, key_buf, LESS_THAN, -1)==10);

    /* GREATER_THAN για "User_094" ("User_095".."User_099") -> 5 * 2 = 10 εγγραφές */
    memset(key_buf, 0, sizeof(key_buf));
    snprintf(key_buf, sizeof(key_buf), "User_094");
    assert(count_isam_matches(fd, key_buf, GREATER_THAN, -1)==10);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx_file)==ISAM_OK);
    printf("[PASS] test_string_index (200 entries, 25-byte unaligned keys)\n");
}

int main(void){
    BF_Init(LRU);

    test_int_index();
    test_string_index();

    ISAM_Close();
    printf("All standalone ISAM sort tests passed! (Total I/Os: %ld)\n", total_ios);
    return 0;
}
