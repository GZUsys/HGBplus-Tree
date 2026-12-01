#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <cassert>
// #include <x86intrin.h>
// #include <malloc.h>
#include <stdint.h>
#include <time.h>
// #include <stdbool.h>
// #include <emmintrin.h>
#include <libpmemobj.h>
#include <sys/stat.h>
#include <atomic>
#include <vector>
#include <algorithm>
#include <array>
#include <pthread.h>

#define mfence() asm volatile("mfence" ::: "memory")
#define bitScan(x) __builtin_ffs(x)
#define countBit(x) __builtin_popcount(x)

#define CACHE_LINE_SIZE 64
#define NODE_SIZE 30 // 14, 30, 62, 126, 254 entries
#define NODE_SIZE_BYTES ((NODE_SIZE + 2) * 16)
#define HALF_SIZE (NODE_SIZE / 2)
#define ENTRY_SIZE 16
#define WRITER_BUFFER_INDEX (HALF_SIZE - 3)
#define WRITER_BUFFER_ENTRY_NUM 3
#define MID_NODE_SIZE HALF_SIZE
#define BITMAP_FULL_MASK 0x3fffffff
#define PM_BLOCK_SIZE ((HALF_SIZE + 1) * 16)
#define LOG_AREA_SIZE HALF_SIZE

#define TYPE_LEAF_NODE 1
#define TYPE_INNER_NODE 2
#define TYPE_LOG 3

static uint64_t node_alloc_class_id = 0;
static uint64_t log_alloc_class_id = 1;

extern char* start_addr;
extern char* curr_addr;
extern int worker_thread_num;
extern int mfencenum;
extern int clflushnum;
extern int splitnum;
extern int falsedelete;
extern int falsefind;
extern int sortleftnum;
extern int sortrightnum;
extern int sortrighttoleftnum;
extern int addlognum;

typedef struct tree tree;
typedef struct entry entry;
typedef struct innerNode innerNode;
typedef struct header header;
typedef struct leafNode leafNode;
typedef struct LOG LOG;
typedef struct BloomFilter BloomFilter;

struct entry {
    unsigned long key;
    void* ptr;
};

struct LOG {
    struct entry entries[LOG_AREA_SIZE];
    leafNode* leafNodePtr;
    pthread_t tid;
};

struct tree {
    int height;
    void* root;
    LOG* log_area;
};

struct innerNode {
    uint32_t num;                    // 4B - 当前有效entry数量
    std::atomic<uint32_t> version;   // 4B - 乐观锁版本号
    struct innerNode* nextPtr;       // 8B - 右兄弟指针(用于范围扫描/恢复)
    void* leftmostPtr;               // 8B - 最左子节点指针
    char unused[8];                  // 8B - 填充对齐
    struct entry entries[NODE_SIZE]; // 30 * 16 = 480B
};

struct BloomFilter {
    uint64_t bits;
};

struct header {
    uint8_t sort : 3;
    uint8_t bitmap : 3;
    uint8_t deleted : 1;
    uint8_t min : 1;
    uint8_t left_index;
    uint8_t right_index;
    uint8_t local_left_sorted : 1; // 0: 无序 1: 有序
    // uint8_t local_right_sorted : 1; // 0: 无序 1: 有序
    uint8_t sort_index : 7;
    std::atomic<uint32_t> version;
    BloomFilter filter;
};

struct leafNode {
    // ===== 左半区 (256B) =====
    struct entry left_entries[HALF_SIZE];
    leafNode* nextPtr;
    uint32_t left_lock;
    uint32_t right_lock;
    // ===== 右半区 (256B) =====
    struct entry right_entries[HALF_SIZE];
    struct header header;
};

POBJ_LAYOUT_BEGIN(whgbtree);
POBJ_LAYOUT_TOID(whgbtree, leafNode);
POBJ_LAYOUT_TOID(whgbtree, innerNode);
POBJ_LAYOUT_TOID(whgbtree, LOG);
POBJ_LAYOUT_END(whgbtree);
PMEMobjpool* pop;

pthread_mutex_t LOCK_LOG;

void add_entry_to_log(LOG* mylog, leafNode* node, entry* entries, int partition, int count);
LOG* allocLOG();
innerNode* allocInnerNode();
leafNode* allocLeafNode();
int file_exists(const char* filename);
void openPmemobjPool();
tree* InitTree(int threadNum);
leafNode* FindLeafNode_b(tree* t, unsigned long key);
leafNode* FindLeafNode_t(tree* t, unsigned long key);
int SearchInner(innerNode* node, unsigned long key);
int SearchSort(entry entries[], unsigned long key, int left, int right);
void SortLnode(entry entry[], int start, int end, int pos[]);
void QuickSort(entry* a, int low, int high);
void SelectSort(entry entries[], int n);
void* Lookup_b(tree* t, unsigned long key);
void* Lookup_t(tree* t, unsigned long key);
void RangeLookUp(tree* t, unsigned long startKey, unsigned long endKey, bool method);
void Insert_b(tree* t, unsigned long key, void* value, LOG* mylog);
void Insert_t(tree* t, uint64_t ii, unsigned long key, void* value, LOG* mylog);
void DirectInsertLeaf(tree* t, leafNode* node, unsigned long key, void* value, LOG* mylog);
void SortLeft(tree* t, leafNode* node, LOG* mylog);
void SortRight(tree* t, leafNode* node, LOG* mylog);
void SortRightToLeft(tree* t, leafNode* node);
leafNode* SplitLeaf(leafNode* node);
int GetMidLocation(entry entries[], unsigned long key, int left, int right);
void AddInode(tree* t, void* currentNode, unsigned long key, void* splitNode, unsigned int height, bool method);
void InodeSplit(tree* t, innerNode* iNode, unsigned long key, void* node, unsigned int height, bool method);
void Delete(tree* t, unsigned long key, bool method);
void DelINode(tree* t, unsigned long key, int height);
void DestroyTree(tree* t);

static inline unsigned long ffz(unsigned long word) {
    asm("rep; bsf %1,%0"
        : "=r"(word)
        : "r"(~word));
    return word;
}

static inline void asm_clflush(volatile uint64_t* addr) {
    asm volatile(".byte 0x66; clflush %0" : "+m"(*(volatile char*)(addr)));
}

void clflush(void* data, int len) {
    volatile char* ptr = (char*)((unsigned long)data & ~(CACHE_LINE_SIZE - 1));
    for (; ptr < data + len; ptr += CACHE_LINE_SIZE) {
        asm volatile(".byte 0x66; clflush %0" : "+m"(*((volatile char*)ptr)));
        // printf("clflush ptr: %p, data: %p, len: %d\n", ptr, data, len);
        clflushnum++;
    }
    mfence();
    mfencenum++;
}

// flush key from end to begin
void insclflushmore(void* end, void* begin) {
    volatile char* bptr = (char*)((unsigned long)begin & ~(CACHE_LINE_SIZE - 1));
    volatile char* eptr = (char*)((unsigned long)end & ~(CACHE_LINE_SIZE - 1));
    for (; eptr >= bptr; eptr = eptr - CACHE_LINE_SIZE) {
        asm volatile(".byte 0x66; clflush %0" : "+m"(*((volatile char*)eptr)));
        clflushnum++;
    }
    mfence();
    mfencenum++;
}

// flush key from begin to end
void delclflushmore(void* begin, void* end) {
    volatile char* bptr = (char*)((unsigned long)begin & ~(CACHE_LINE_SIZE - 1));
    volatile char* eptr = (char*)((unsigned long)end & ~(CACHE_LINE_SIZE - 1));
    for (; bptr <= eptr; bptr += CACHE_LINE_SIZE) {
        asm volatile(".byte 0x66; clflush %0" : "+m"(*((volatile char*)bptr)));
        clflushnum++;
    }
    mfence();
    mfencenum++;
}

static inline int hash_tid(pthread_t tid, int mod) {
    uint64_t x = (uint64_t)tid;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;

    return x % mod;
}

uint8_t hash1(uint64_t key) {
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdULL;
    key ^= key >> 33;
    key *= 0xc4ceb9fe1a85ec53ULL;
    key ^= key >> 33;
    return key & 63;
}

uint8_t hash2(uint64_t key) {
    key ^= key >> 31;
    key *= 0x9e3779b97f4a7c15ULL;
    key ^= key >> 27;
    key *= 0x94d049bb133111ebULL;
    key ^= key >> 30;
    return key & 63;
}

void bloom_insert(BloomFilter* filter, uint64_t key) {
    uint8_t h1 = hash1(key);
    uint8_t h2 = hash2(key);
    filter->bits |= ((uint64_t)1 << h1);
    filter->bits |= ((uint64_t)1 << h2);
}

int bloom_maybe_contains(BloomFilter* filter, uint64_t key) {
    uint8_t h1 = hash1(key);
    uint8_t h2 = hash2(key);
    return ((filter->bits & ((uint64_t)1 << h1)) && (filter->bits & ((uint64_t)1 << h2)));
}

int lazyfield_count(uint8_t bitmap) {
    return countBit(bitmap);
}

int comparebitmap(uint8_t bitmap, int pos) {
    if (bitmap & (1UL << pos)) {
        return 1;
    }
    return 0;
}

void add_entry_to_log(LOG* mylog, leafNode* node, entry* entries, int partition, int count) {
    addlognum++;

    memcpy(mylog->entries, entries, count * ENTRY_SIZE);
    mylog->leafNodePtr = (leafNode*)((uintptr_t)node | ((uintptr_t)partition << 48));

    clflush(mylog, PM_BLOCK_SIZE);
    // clflush(mylog, sizeof(LOG));
}

void setRoot(tree* t, innerNode* newRoot) {
    t->root = newRoot;
    t->height++;
    clflush(t, ENTRY_SIZE);
}

void setNewRoot(innerNode* newRoot, void* currentNode, unsigned long key, void* splitNode) {
    newRoot->leftmostPtr = currentNode;
    newRoot->entries[0].key = key;
    newRoot->entries[0].ptr = splitNode;
    newRoot->num = 1;
    clflush(newRoot, CACHE_LINE_SIZE);
}

unsigned int getlock(std::atomic<uint32_t>* version) {
    return version->load(std::memory_order_acquire);
}

uint32_t vlock(std::atomic<uint32_t>* version) {
    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t ver = version->load(std::memory_order_acquire);
    if (ver < 2) {
        uint32_t new_ver = 3;
        if (version->compare_exchange_weak(ver, new_ver)) {
            return new_ver;
        }
        return 0;
    } else {
        if ((ver & 1) == 0 && version->compare_exchange_weak(ver, ver + 1)) {
            return ver;
        }
    }
    return 0;
}

void vunlock(std::atomic<uint32_t>* version) {
    version->fetch_add(1, std::memory_order_release);
}

uint32_t lockstatus(std::atomic<uint32_t>* version) {
    return version->load(std::memory_order_acquire) & 1;
}

LOG* occupyLog(tree* t, pthread_t TID) {
    pthread_mutex_lock(&LOCK_LOG);

    LOG* logs = t->log_area;
    int hash = hash_tid(TID, worker_thread_num);

    if (logs[hash].tid == 0) {
        logs[hash].tid = TID;
        pthread_mutex_unlock(&LOCK_LOG);
        return &logs[hash];
    }

    for (int i = (hash + 1) % worker_thread_num; i != hash; i = (i + 1) % worker_thread_num) {
        if (logs[i].tid == 0) {
            logs[i].tid = TID;
            pthread_mutex_unlock(&LOCK_LOG);
            return &logs[i];
        }
    }

    pthread_mutex_unlock(&LOCK_LOG);
    return NULL;
}

LOG* allocLOG() {
    TOID(LOG)
    p;

    int ret = pmemobj_xalloc(pop, &p.oid, sizeof(LOG) * worker_thread_num, 0,
                             POBJ_FLAG_ZERO | POBJ_CLASS_ID(log_alloc_class_id),
                             NULL, NULL);

    if (ret != 0) {
        fprintf(stderr, "Alloc LOG failed: %s\n", pmemobj_errormsg());
        return nullptr;
    }

    LOG* _LOG = (LOG*)pmemobj_direct(p.oid);

    printf("_LOG = %p | cacheline = %p\n", (void*)_LOG, (char*)((unsigned long)_LOG & ~(CACHE_LINE_SIZE - 1)));

    return _LOG;
}

innerNode* allocInnerNode() {
    TOID(innerNode)
    p;

    // int ret = pmemobj_xalloc(pop, &p.oid, sizeof(innerNode), TYPE_INNER_NODE,
    //                          POBJ_FLAG_ZERO | POBJ_CLASS_ID(node_alloc_class_id),
    //                          NULL, NULL);

    int ret = pmemobj_xalloc(pop, &p.oid, sizeof(innerNode), 0,
                             POBJ_CLASS_ID(node_alloc_class_id),
                             NULL, NULL);

    if (ret != 0) {
        fprintf(stderr, "Alloc InnerNode failed: %s\n", pmemobj_errormsg());
        return nullptr;
    }

    innerNode* _innerNode = (innerNode*)pmemobj_direct(p.oid);
    _innerNode->version.store(2, std::memory_order_release);
    _innerNode->leftmostPtr = NULL;
    _innerNode->nextPtr = NULL;
    _innerNode->num = 0;

    return _innerNode;
}

leafNode* allocLeafNode() {
    TOID(leafNode)
    p;

    // int ret = pmemobj_xalloc(pop, &p.oid, sizeof(leafNode), TYPE_LEAF_NODE,
    //                          POBJ_FLAG_ZERO | POBJ_CLASS_ID(node_alloc_class_id),
    //                          NULL, NULL);

    int ret = pmemobj_xalloc(pop, &p.oid, sizeof(leafNode), 0,
                             POBJ_CLASS_ID(node_alloc_class_id),
                             NULL, NULL);

    if (ret != 0) {
        fprintf(stderr, "Alloc LeafNode failed: %s\n", pmemobj_errormsg());
        return nullptr;
    }

    leafNode* _leafNode = (leafNode*)pmemobj_direct(p.oid);

    // printf("_leafNode = %p | cacheline = %p\n", (void*)_leafNode, (char*)((unsigned long)_leafNode & ~(CACHE_LINE_SIZE - 1)));

    _leafNode->nextPtr = NULL;
    _leafNode->left_lock = 0;
    _leafNode->right_lock = 0;

    // 初始化 header
    _leafNode->header.sort = 0;
    _leafNode->header.bitmap = 0;
    _leafNode->header.deleted = 0;
    _leafNode->header.min = 0;
    _leafNode->header.left_index = 0;
    _leafNode->header.right_index = 0;
    _leafNode->header.local_left_sorted = 0;
    _leafNode->header.sort_index = HALF_SIZE;
    _leafNode->header.filter.bits = 0;
    _leafNode->header.version.store(2, std::memory_order_release);

    return _leafNode;
}

int file_exists(const char* filename) {
    struct stat buffer;
    return stat(filename, &buffer);
}

void openPmemobjPool() {
    printf("use pmdk!\n");
    char pathname[100] = "/pmem0/HGBTree/pmempool";
    int sds_write_value = 0;
    pmemobj_ctl_set(NULL, "sds.at_create", &sds_write_value);

    if (file_exists(pathname) != 0) {
        printf("create new pm pool...\n");
        if ((pop = pmemobj_create(pathname, POBJ_LAYOUT_NAME(whgbtree),
                                  (uint64_t)100ULL * 1024ULL * 1024ULL * 1024ULL, 0666))
            == NULL) {
            perror("failed to create pm pool...\n");
            return;
        }
    } else {
        printf("open existing pm pool...\n");
        if ((pop = pmemobj_open(pathname, POBJ_LAYOUT_NAME(whgbtree))) == NULL) {
            perror("failed to open pm pool...\n");
            return;
        }
    }

    struct pobj_alloc_class_desc acNode;
    acNode.unit_size = sizeof(leafNode); // 512B 大小
    acNode.alignment = 256;              // 确保 pmemobj_direct() 返回的地址是 256B 对齐
    acNode.units_per_block = 512;        // 每次分配 512 * 512B 的连续空间
    acNode.header_type = POBJ_HEADER_NONE;
    // acNode.header_type = POBJ_HEADER_COMPACT; // 推荐。包含 8B OID 和 8B 类型/大小信息。
    if (pmemobj_ctl_set(pop, "heap.alloc_class.new.desc", &acNode) != 0) {
        fprintf(stderr, "Failed to create Node alloc class: %s\n",
                pmemobj_errormsg());
        exit(1);
    }
    node_alloc_class_id = acNode.class_id;
    printf("Registered Node alloc class: id = %lu, unit = %u, align = %u\n",
           (unsigned long)node_alloc_class_id, acNode.unit_size, acNode.alignment);

    struct pobj_alloc_class_desc acLOG;
    acLOG.unit_size = sizeof(LOG) * worker_thread_num; // 256B，单个 LOG 大小
    acLOG.alignment = 256;                             // 256B 对齐，保证每个 LOG 都在 cache line 行首
    acLOG.units_per_block = 1;                         // 每次分配 128 个 unit 的块，减少全局堆争用
    acLOG.header_type = POBJ_HEADER_NONE;              // LOG 只分配一次，不在热路径，COMPACT 即可
    // acLOG.header_type = POBJ_HEADER_COMPACT; // LOG 只分配一次，不在热路径，COMPACT 即可
    if (pmemobj_ctl_set(pop, "heap.alloc_class.new.desc", &acLOG) != 0) {
        fprintf(stderr, "Failed to create LOG alloc class: %s\n", pmemobj_errormsg());
        exit(1);
    }
    log_alloc_class_id = acLOG.class_id;
    printf("Registered LOG alloc class: id = %lu, unit = %u, align = %u\n",
           (unsigned long)log_alloc_class_id, acLOG.unit_size, acLOG.alignment);
}

void DestroyTree(tree* t) {
    if (t == NULL)
        return;

    pthread_mutex_destroy(&LOCK_LOG);

    if (t->log_area != NULL) {
        PMEMoid oid = pmemobj_oid(t->log_area);
        pmemobj_free(&oid);
        t->log_area = NULL;
    }

    free(t);
    t = NULL;

    if (pop != NULL) {
        pmemobj_close(pop);
        pop = NULL;
    }
}

tree* InitTree() {
    openPmemobjPool();
    tree* t = (tree*)malloc(sizeof(tree));
    t->root = allocLeafNode();
    t->height = 1;
    printf("worker_thread_num = %d\n", worker_thread_num);
    printf("HDB+-Tree_OPT2 initialized. NODE_SIZE_BYTES = %d, NODE_SIZE = %d, HALF_SIZE = %d, LOG_AREA_SIZE = %d, WRITER_BUFFER_INDEX = %d, PM_BLOCK_SIZE = %d\n",
           NODE_SIZE_BYTES, NODE_SIZE, HALF_SIZE, LOG_AREA_SIZE, WRITER_BUFFER_INDEX, PM_BLOCK_SIZE);
    printf("LOG_SIZE = %d bytes, leafNode_SIZE = %d bytes, innerNode_SIZE = %d bytes\n",
           sizeof(LOG), sizeof(leafNode), sizeof(innerNode));
    t->log_area = allocLOG();
    pthread_mutex_init(&LOCK_LOG, NULL);
    return t;
}

leafNode* FindLeafNode_b(tree* t, unsigned long key) {
    innerNode* iNode;
    int i, lo, hi, mid, level;
    uint32_t _version, _num;

restart:
    iNode = (innerNode*)t->root;
    level = t->height;

    for (i = level; i > 1; i--) {
        _version = getlock(&iNode->version);

        if (_version & 1) {
            goto restart;
        }

        lo = 0;
        _num = iNode->num;
        while (lo < _num) {
            mid = lo + ((_num - lo) >> 1);
            if (key < iNode->entries[mid].key)
                _num = mid;
            else
                lo = mid + 1U;
        }
        if (_version != getlock(&iNode->version)) {
            goto restart;
        }
        if (lo == 0U)
            iNode = (innerNode*)iNode->leftmostPtr;
        else
            iNode = (innerNode*)iNode->entries[lo - 1].ptr;
    }

    return (leafNode*)iNode;
}

leafNode* FindLeafNode_t(tree* t, unsigned long key) {
    innerNode* iNode;
    int i, j, level;
    uint32_t _version, _num;
    void* next_ptr;

restart:
    iNode = (innerNode*)t->root;
    level = t->height;

    for (i = level; i > 1; i--) {
        _version = getlock(&iNode->version);

        if (_version & 1) {
            goto restart;
        }

        _num = iNode->num;
        next_ptr = iNode->leftmostPtr;
        if (_num > 0 && key >= iNode->entries[0].key) {
            j = 1;
            while (j < _num && key >= iNode->entries[j].key) {
                j++;
            }
            next_ptr = iNode->entries[j - 1].ptr;
        }
        if (_version != getlock(&iNode->version)) {
            goto restart;
        }
        iNode = (innerNode*)next_ptr;
    }

    return (leafNode*)iNode;
}

innerNode* FindInnerNode_b(tree* t, unsigned long key, unsigned int height) {
    innerNode* iNode;
    int lo, hi, mid, level;
    uint32_t _version, _num;

restart:
    iNode = (innerNode*)t->root;
    level = height;

    for (; level > 2; level--) {
        _version = getlock(&iNode->version);

        if (_version & 1) {
            goto restart;
        }

        lo = 0;
        _num = iNode->num;
        while (lo < _num) {
            mid = lo + ((_num - lo) >> 1);
            if (key < iNode->entries[mid].key)
                _num = mid;
            else
                lo = mid + 1;
        }
        if (_version != getlock(&iNode->version)) {
            goto restart;
        }
        if (lo == 0)
            iNode = (innerNode*)iNode->leftmostPtr;
        else
            iNode = (innerNode*)iNode->entries[lo - 1].ptr;
    }

    return iNode;
}

innerNode* FindInnerNode_t(tree* t, unsigned long key, unsigned int height) {
    innerNode* iNode;
    int i, j, level;
    uint32_t _version, _num;
    void* next_ptr;

restart:
    iNode = (innerNode*)t->root;
    level = height;

    for (; level > 2; level--) {
        _version = getlock(&iNode->version);

        if (_version & 1) {
            goto restart;
        }

        _num = iNode->num;
        next_ptr = iNode->leftmostPtr;

        if (_num > 0 && key >= iNode->entries[0].key) {
            int j = 1;
            while (j < _num && key >= iNode->entries[j].key) {
                j++;
            }
            next_ptr = iNode->entries[j - 1].ptr;
        }
        if (_version != getlock(&iNode->version)) {
            goto restart;
        }
        iNode = (innerNode*)next_ptr;
    }

    return iNode;
}

int SearchInner(innerNode* node, unsigned long key) {
    int low = 0, mid = 0, n = node->num, high = node->num - 1;

    while (low <= high) {
        mid = low + (high - low) / 2;
        if (node->entries[mid].key > key) {
            high = mid - 1;
        } else if (node->entries[mid].key < key) {
            low = mid + 1;
        } else
            return mid;
    }
    if (low < n) {
        return low;
    }

    return -1;
}

int SearchSort(entry entries[], unsigned long key, int left, int right) {
    int mid = 0, n = right + 1;

    while (left <= right) {
        mid = left + (right - left) / 2;
        if (entries[mid].key > key) {
            right = mid - 1;
        } else if (entries[mid].key < key) {
            left = mid + 1;
        } else {
            return mid;
        }
    }

    if (left < n) {
        return left;
    }
    return -1;
}

void SortLnode(entry entry[], int start, int end, int pos[]) {
    if (start >= end)
        return;

    int pos_start = pos[start];
    unsigned long key = entry[pos_start].key;
    int l, r;

    l = start;
    r = end;
    while (l < r) {
        while ((l < r) && (entry[pos[r]].key > key))
            r--;
        if (l < r) {
            pos[l] = pos[r];
            l++;
        }
        while ((l < r) && (entry[pos[l]].key <= key))
            l++;
        if (l < r) {
            pos[r] = pos[l];
            r--;
        }
    }
    pos[l] = pos_start;
    SortLnode(entry, start, l - 1, pos);
    SortLnode(entry, l + 1, end, pos);
}

void QuickSort(entry* entries, int low, int high) {
    int i = low;
    int j = high;
    unsigned long key = entries[i].key;
    void* ptr = entries[i].ptr;

    while (i < j) {
        while (i < j && entries[j].key >= key) {
            j--;
        }
        entries[i] = entries[j];

        while (i < j && entries[i].key <= key) {
            i++;
        }
        entries[j] = entries[i];
    }
    entries[i].key = key;
    entries[i].ptr = ptr;
    if (i - 1 > low) {
        QuickSort(entries, low, i - 1);
    }
    if (i + 1 < high) {
        QuickSort(entries, i + 1, high);
    }
    return;
}

void SelectSort(entry entries[], int n) {
    int i, j;
    int min = 0;
    for (i = 0; i < n - 1; i++) {
        min = i;
        for (j = i + 1; j < n; j++) {
            if (entries[min].key > entries[j].key) {
                min = j;
            }
        }
        if (min != i) {
            entry temp = entries[min];
            entries[min] = entries[i];
            entries[i] = temp;
        } else {
            continue;
        }
    }
}

void* Lookup_b(tree* t, unsigned long key) {
    innerNode* iNode;
    leafNode* node;
    int i, lockLocation, index;
    int left, right, mid;
    int _sort, _bitmap, _left_index, _right_index, _version, _local_left_sorted;
    int _left_lock, _right_lock;

restart:
    node = FindLeafNode_b(t, key);
    _version = getlock(&node->header.version);
    _sort = node->header.sort;

    if (_sort == 3) {
        _bitmap = node->header.bitmap;
        for (i = 0; i < 3; i++) {
            index = WRITER_BUFFER_INDEX + i;
            if (_bitmap & (1UL << i) && node->right_entries[index].key == key) {
                if (_version != getlock(&node->header.version)) {
                    goto restart;
                }
                return node->right_entries[index].ptr;
            }
        }
        // search left_entries
        _left_lock = node->left_lock;
        left = 0;
        right = HALF_SIZE - 1;
        while (left <= right) {
            mid = left + (right - left) / 2;
            if (node->left_entries[mid].key > key) {
                right = mid - 1;
            } else if (node->left_entries[mid].key < key) {
                left = mid + 1;
            } else {
                if (mid == 0 && node->header.min == 1) {
                    return NULL;
                }
                if (mid >= _left_lock) {
                    goto restart;
                }
                return node->left_entries[mid].ptr;
            }
        }
        // search right_entries
        _right_lock = node->right_lock;
        _right_index = node->header.right_index;
        for (i = 0; i < _right_index; i++) {
            if (node->right_entries[i].key == key) {
                if (i >= _right_lock) {
                    goto restart;
                }
                return node->right_entries[i].ptr;
            }
        }
    } else if (_sort == 0) {
        _bitmap = node->header.bitmap;
        for (i = 0; i < 3; i++) {
            index = WRITER_BUFFER_INDEX + i;
            if (_bitmap & (1UL << i) && node->right_entries[index].key == key) {
                if (_version != getlock(&node->header.version)) {
                    goto restart;
                }
                return node->right_entries[index].ptr;
            }
        }
        // search left_entries
        _left_lock = node->left_lock;
        _left_index = node->header.left_index;
        _local_left_sorted = node->header.local_left_sorted;
        if (_local_left_sorted == 1) {
            left = 0;
            right = _left_index - 1;
            while (left <= right) {
                mid = left + (right - left) / 2;
                if (node->left_entries[mid].key > key) {
                    right = mid - 1;
                } else if (node->left_entries[mid].key < key) {
                    left = mid + 1;
                } else {
                    if (mid == 0 && node->header.min == 1) {
                        return NULL;
                    }
                    if (mid >= _left_lock) {
                        goto restart;
                    }
                    return node->left_entries[mid].ptr;
                }
            }
        } else {
            for (i = 0; i < _left_index; i++) {
                if (node->left_entries[i].key == key) {
                    if (i == 0 && node->header.min == 1) {
                        return NULL;
                    }
                    if (i >= _left_lock) {
                        goto restart;
                    }
                    return node->left_entries[i].ptr;
                }
            }
        }
        // search right_entries
        _right_lock = node->right_lock;
        _right_index = node->header.right_index;
        for (i = 0; i < _right_index; i++) {
            if (node->right_entries[i].key == key) {
                if (i >= _right_lock) {
                    goto restart;
                }
                return node->right_entries[i].ptr;
            }
        }
    } else {
        // search left_entries
        left = 0;
        right = HALF_SIZE - 1;
        while (left <= right) {
            mid = left + (right - left) / 2;
            if (node->left_entries[mid].key > key) {
                right = mid - 1;
            } else if (node->left_entries[mid].key < key) {
                left = mid + 1;
            } else {
                if (mid == 0 && node->header.min == 1) {
                    return NULL;
                }
                if (_version != getlock(&node->header.version)) {
                    goto restart;
                }
                return node->left_entries[mid].ptr;
            }
        }
        // search right_entries
        left = 0;
        right = HALF_SIZE - 1;
        while (left <= right) {
            mid = left + (right - left) / 2;
            if (node->right_entries[mid].key > key) {
                right = mid - 1;
            } else if (node->right_entries[mid].key < key) {
                left = mid + 1;
            } else {
                if (_version != getlock(&node->header.version)) {
                    goto restart;
                }
                return node->right_entries[mid].ptr;
            }
        }
    }
    return NULL;
}

void* Lookup_t(tree* t, unsigned long key) {
    innerNode* iNode;
    leafNode* node;
    int i, lockLocation, index;
    int _sort, _bitmap, _left_index, _right_index, _version;
    int _left_lock, _right_lock;

restart:
    node = FindLeafNode_t(t, key);
    _version = getlock(&node->header.version);
    _sort = node->header.sort;

    if (_sort == 3) {
        _bitmap = node->header.bitmap;
        for (i = 0; i < 3; i++) {
            index = WRITER_BUFFER_INDEX + i;
            if (_bitmap & (1UL << i) && node->right_entries[index].key == key) {
                if (_version != getlock(&node->header.version)) {
                    goto restart;
                }
                return node->right_entries[index].ptr;
            }
        }
        // search left_entries
        _left_lock = node->left_lock;
        for (i = 0; i < HALF_SIZE; i++) {
            if (node->left_entries[i].key <= key) {
                if (node->left_entries[i].key == key) {
                    if (i == 0 && node->header.min == 1) {
                        return NULL;
                    }
                    if (i >= _left_lock) {
                        goto restart;
                    }
                    return node->left_entries[i].ptr;
                }
            } else {
                break;
            }
        }
        // search right_entries
        _right_lock = node->right_lock;
        _right_index = node->header.right_index;
        for (i = 0; i < _right_index; i++) {
            if (node->right_entries[i].key == key) {
                if (i >= _right_lock) {
                    goto restart;
                }
                return node->right_entries[i].ptr;
            }
        }
    } else if (_sort == 0) {
        _bitmap = node->header.bitmap;
        for (i = 0; i < 3; i++) {
            index = WRITER_BUFFER_INDEX + i;
            if (_bitmap & (1UL << i) && node->right_entries[index].key == key) {
                if (_version != getlock(&node->header.version)) {
                    goto restart;
                }
                return node->right_entries[index].ptr;
            }
        }
        // search left_entries
        _left_lock = node->left_lock;
        _left_index = node->header.left_index;
        for (i = 0; i < _left_index; i++) {
            if (node->left_entries[i].key == key) {
                if (i == 0 && node->header.min == 1) {
                    return NULL;
                }
                if (i >= _left_lock) {
                    goto restart;
                }
                return node->left_entries[i].ptr;
            }
        }
        // search right_entries
        _right_lock = node->right_lock;
        _right_index = node->header.right_index;
        for (i = 0; i < _right_index; i++) {
            if (node->right_entries[i].key == key) {
                if (i >= _right_lock) {
                    goto restart;
                }
                return node->right_entries[i].ptr;
            }
        }
    } else {
        // search left_entries
        for (i = 0; i < HALF_SIZE; i++) {
            if (node->left_entries[i].key <= key) {
                if (node->left_entries[i].key == key) {
                    if (i == 0 && node->header.min == 1) {
                        return NULL;
                    }
                    if (_version != getlock(&node->header.version)) {
                        goto restart;
                    }
                    return node->left_entries[i].ptr;
                }
            } else {
                break;
            }
        }
        // search right_entries
        for (i = 0; i < HALF_SIZE; i++) {
            if (node->right_entries[i].key <= key) {
                if (node->right_entries[i].key == key) {
                    if (_version != getlock(&node->header.version)) {
                        goto restart;
                    }
                    return node->right_entries[i].ptr;
                }
            } else {
                break;
            }
        }
    }

    return NULL;
}

void RangeLookUp(tree* t, unsigned long startKey, unsigned long endKey, bool method) {
    int i, num, count = 0, searchCount = 0;
    int _version, _sort, _right_index, _left_index, _bitmap;

restart:
    leafNode *startNode, *endNode, *nowNode, *_nextPtr;
    if (method) {
        startNode = FindLeafNode_b(t, startKey);
        endNode = FindLeafNode_b(t, endKey);
    } else {
        startNode = FindLeafNode_t(t, startKey);
        endNode = FindLeafNode_t(t, endKey);
    }
    static thread_local std::array<uint64_t, 10000> buf;
    // memset(buf.data(), 0, sizeof(buf));
    if (startNode != endNode) {
    startRestart1:
        _version = getlock(&startNode->header.version);
        _sort = startNode->header.sort;
        _nextPtr = startNode->nextPtr;
        if (_version & 1) {
            goto restart;
        }

        if (_sort == 3) {
            _right_index = startNode->header.right_index;
            _bitmap = startNode->header.bitmap;
            if (startNode->left_entries[0].key >= startKey && startNode->header.min != 1) {
                buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[0].ptr);
            }
            for (i = 1; i < HALF_SIZE; i++) {
                if (startNode->left_entries[i].key >= startKey) {
                    for (; i < HALF_SIZE; i++) {
                        buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[i].ptr);
                    }
                    break;
                }
            }
            for (i = 0; i < _right_index; i++) {
                if (startNode->right_entries[i].key >= startKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[i].ptr);
                }
            }
            for (i = 0; i < 3; i++) {
                num = WRITER_BUFFER_INDEX + i;
                if ((_bitmap & 1UL << i) && startNode->right_entries[num].key >= startKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[num].ptr);
                }
            }
        } else if (_sort == 0) {
            // entry minEntry = startNode->header.left_index != 0 ? startNode->left_entries[0] : startNode->right_entries[0];
            // if (minEntry.key >= startKey && startNode->header.min != 1) {
            //     buf[searchCount++] = reinterpret_cast<uint64_t>(minEntry.ptr);
            // }
            if (startNode->left_entries[0].key >= startKey && startNode->header.min != 1) {
                buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[0].ptr);
            }
            _left_index = startNode->header.left_index;
            _right_index = startNode->header.right_index;
            _bitmap = startNode->header.bitmap;
            if (startNode->header.local_left_sorted == 1) {
                for (i = 1; i < _left_index; i++) {
                    if (startNode->left_entries[i].key >= startKey) {
                        for (; i < _left_index; i++) {
                            buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[i].ptr);
                        }
                        break;
                    }
                }
            } else {
                for (i = 1; i < _left_index; i++) {
                    if (startNode->left_entries[i].key >= startKey) {
                        buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[i].ptr);
                    }
                }
            }
            for (i = 0; i < _right_index; i++) {
                if (startNode->right_entries[i].key >= startKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[i].ptr);
                }
            }
            for (i = 0; i < 3; i++) {
                num = WRITER_BUFFER_INDEX + i;
                if ((_bitmap & 1UL << i) && startNode->right_entries[num].key >= startKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[num].ptr);
                }
            }
        } else {
            for (i = 0; i < HALF_SIZE; i++) {
                if (startNode->left_entries[i].key >= startKey) {
                    for (; i < HALF_SIZE; i++) {
                        buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[i].ptr);
                    }
                    break;
                }
            }
            for (i = 0; i < HALF_SIZE; i++) {
                if (startNode->right_entries[i].key >= startKey) {
                    for (; i < HALF_SIZE; i++) {
                        buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[i].ptr);
                    }
                    break;
                }
            }
        }

        count = searchCount;
        if (_version != getlock(&startNode->header.version)) {
            searchCount = 0;
            goto startRestart1;
        }

        nowNode = _nextPtr;
        if (_nextPtr != startNode->nextPtr) {
            nowNode = NULL;
            searchCount = 0;
            startNode = startNode->nextPtr;
            goto startRestart1;
        }

    nextRestart1:
        while (nowNode != endNode) {
            count = searchCount;
            _version = getlock(&nowNode->header.version);
            _sort = nowNode->header.sort;
            if (_sort == 3) {
                _right_index = nowNode->header.right_index;
                _bitmap = nowNode->header.bitmap;
                if (nowNode->header.min != 1) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->left_entries[0].ptr);
                }
                for (i = 1; i < HALF_SIZE; i++) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->left_entries[i].ptr);
                }
                for (i = 0; i < _right_index; i++) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->right_entries[i].ptr);
                }
                for (i = 0; i < 3; i++) {
                    if (_bitmap & 1UL << i) {
                        buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->right_entries[WRITER_BUFFER_INDEX + i].ptr);
                    }
                }
            } else if (_sort == 0) {
                // entry minEntry = nowNode->header.left_index != 0 ? nowNode->left_entries[0] : nowNode->right_entries[0];
                // if (nowNode->header.min != 1) {
                //     buf[searchCount++] = reinterpret_cast<uint64_t>(minEntry.ptr);
                // }
                if (nowNode->header.min != 1) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->left_entries[0].ptr);
                }
                _left_index = nowNode->header.left_index;
                _right_index = nowNode->header.right_index;
                _bitmap = nowNode->header.bitmap;
                for (i = 1; i < _left_index; i++) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->left_entries[i].ptr);
                }
                for (i = 0; i < _right_index; i++) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->right_entries[i].ptr);
                }
                for (i = 0; i < 3; i++) {
                    if (_bitmap & 1UL << i) {
                        buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->right_entries[WRITER_BUFFER_INDEX + i].ptr);
                    }
                }
            } else {
                for (i = 0; i < HALF_SIZE; i++) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->left_entries[i].ptr);
                }
                for (i = 0; i < HALF_SIZE; i++) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(nowNode->right_entries[i].ptr);
                }
            }

            if (_version != getlock(&nowNode->header.version)) {
                searchCount = count;
                goto nextRestart1;
            }
            nowNode = nowNode->nextPtr;
        }

    endRestart1:
        count = searchCount;
        _version = getlock(&endNode->header.version);
        _sort = endNode->header.sort;
        if (_version & 1) {
            goto restart;
        }

        if (_sort == 3) {
            _right_index = endNode->header.right_index;
            _bitmap = endNode->header.bitmap;
            if (endNode->left_entries[0].key <= endKey && endNode->header.min != 1) {
                buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->left_entries[0].ptr);
            }
            for (i = 1; i < HALF_SIZE; i++) {
                if (endNode->left_entries[i].key > endKey) {
                    break;
                }
                buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->left_entries[i].ptr);
            }
            for (i = 0; i < _right_index; i++) {
                if (endNode->right_entries[i].key <= endKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->right_entries[i].ptr);
                }
            }
            for (i = 0; i < 3; i++) {
                num = WRITER_BUFFER_INDEX + i;
                if ((_bitmap & 1UL << i) && endNode->right_entries[num].key <= endKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->right_entries[num].ptr);
                }
            }
        } else if (_sort == 0) {
            // entry minEntry = endNode->header.left_index != 0 ? endNode->left_entries[0] : endNode->right_entries[0];
            // if (minEntry.key <= endKey && endNode->header.min != 1) {
            //     buf[searchCount++] = reinterpret_cast<uint64_t>(minEntry.ptr);
            // }
            if (endNode->left_entries[0].key <= endKey && endNode->header.min != 1) {
                buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->left_entries[0].ptr);
            }
            _left_index = endNode->header.left_index;
            _right_index = endNode->header.right_index;
            _bitmap = endNode->header.bitmap;
            if (endNode->header.local_left_sorted == 1) {
                for (i = 1; i < _left_index; i++) {
                    if (endNode->left_entries[i].key > endKey) {
                        break;
                    }
                    buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->left_entries[i].ptr);
                }
            } else {
                for (i = 1; i < _left_index; i++) {
                    if (endNode->left_entries[i].key <= endKey) {
                        buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->left_entries[i].ptr);
                    }
                }
            }
            for (i = 0; i < _right_index; i++) {
                if (endNode->right_entries[i].key <= endKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->right_entries[i].ptr);
                }
            }
            for (i = 0; i < 3; i++) {
                num = WRITER_BUFFER_INDEX + i;
                if ((_bitmap & 1UL << i) && endNode->right_entries[num].key <= endKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->right_entries[num].ptr);
                }
            }
        } else {
            for (i = 0; i < HALF_SIZE; i++) {
                if (endNode->left_entries[i].key > endKey) {
                    break;
                }
                buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->left_entries[i].ptr);
            }
            for (i = 0; i < HALF_SIZE; i++) {
                if (endNode->right_entries[i].key > endKey) {
                    break;
                }
                buf[searchCount++] = reinterpret_cast<uint64_t>(endNode->right_entries[i].ptr);
            }
        }

        if (_version != getlock(&endNode->header.version)
            // && _sort != 4
            // && _sort != endNode->header.sort
        ) {
            searchCount = count;
            goto endRestart1;
        }

        if (_sort == 4
            && _sort != endNode->header.sort) {
            endNode = endNode->nextPtr;
            goto endRestart1;
        }
    } else {
    startRestart2:
        count = searchCount;
        _version = getlock(&startNode->header.version);
        _sort = startNode->header.sort;

        if (_sort == 3) {
            _right_index = startNode->header.right_index;
            _bitmap = startNode->header.bitmap;
            if (startNode->left_entries[0].key >= startKey && startNode->left_entries[0].key <= endKey && startNode->header.min != 1) {
                buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[0].ptr);
            }
            for (i = 1; i < HALF_SIZE; i++) {
                if (startNode->left_entries[i].key >= startKey) {
                    for (; i < HALF_SIZE; i++) {
                        if (startNode->left_entries[i].key > endKey) {
                            break;
                        }
                        buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[i].ptr);
                    }
                    break;
                }
            }
            for (i = 0; i < _right_index; i++) {
                if (startNode->right_entries[i].key >= startKey && startNode->right_entries[i].key <= endKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[i].ptr);
                }
            }
            for (i = 0; i < 3; i++) {
                num = WRITER_BUFFER_INDEX + i;
                if ((_bitmap & 1UL << i) && startNode->right_entries[num].key >= startKey && startNode->right_entries[num].key <= endKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[num].ptr);
                }
            }
        } else if (_sort == 0) {
            // entry minEntry = startNode->header.left_index != 0 ? startNode->left_entries[0] : startNode->right_entries[0];
            // if (minEntry.key >= startKey && minEntry.key <= endKey && startNode->header.min != 1) {
            //     buf[searchCount++] = reinterpret_cast<uint64_t>(minEntry.ptr);
            // }
            if (startNode->left_entries[0].key >= startKey && startNode->left_entries[0].key <= endKey && startNode->header.min != 1) {
                buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[0].ptr);
            }
            _left_index = startNode->header.left_index;
            _right_index = startNode->header.right_index;
            _bitmap = startNode->header.bitmap;
            if (startNode->header.local_left_sorted == 1) {
                for (i = 1; i < _left_index; i++) {
                    if (startNode->left_entries[i].key >= startKey) {
                        for (; i < _left_index; i++) {
                            if (startNode->left_entries[i].key > endKey) {
                                break;
                            }
                            buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[i].ptr);
                        }
                        break;
                    }
                }
            } else {
                for (i = 1; i < _left_index; i++) {
                    if (startNode->left_entries[i].key >= startKey && startNode->left_entries[i].key <= endKey) {
                        buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[i].ptr);
                    }
                }
            }
            for (i = 0; i < _right_index; i++) {
                if (startNode->right_entries[i].key >= startKey && startNode->right_entries[i].key <= endKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[i].ptr);
                }
            }
            for (i = 0; i < 3; i++) {
                num = WRITER_BUFFER_INDEX + i;
                if ((_bitmap & 1UL << i) && startNode->right_entries[num].key >= startKey && startNode->right_entries[num].key <= endKey) {
                    buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[num].ptr);
                }
            }
        } else {
            for (i = 0; i < HALF_SIZE; i++) {
                if (startNode->left_entries[i].key >= startKey) {
                    for (; i < HALF_SIZE; i++) {
                        if (startNode->left_entries[i].key > endKey) {
                            break;
                        }
                        buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->left_entries[i].ptr);
                    }
                    break;
                }
            }
            for (i = 0; i < HALF_SIZE; i++) {
                if (startNode->right_entries[i].key >= startKey) {
                    for (; i < HALF_SIZE; i++) {
                        if (startNode->right_entries[i].key > endKey) {
                            break;
                        }
                        buf[searchCount++] = reinterpret_cast<uint64_t>(startNode->right_entries[i].ptr);
                    }
                    break;
                }
            }
        }

        if (_version != getlock(&startNode->header.version)
            // && _sort != 4
            // && _sort != startNode->header.sort
        ) {
            searchCount = count;
            goto startRestart2;
        }

        if (_sort == 4
            && _sort != startNode->header.sort) {
            startNode = startNode->nextPtr;
            goto startRestart2;
        }
    }

    // printf("Range[%llu, %llu]: SearchCount = %d, Count = %d\n", startKey, endKey, searchCount, count);
}

void Insert_b(tree* t, unsigned long key, void* value, LOG* mylog) {
    leafNode *node, *_nextPtr;
    int i, _bitmap, _sort, _left_index, _right_index;

restart:
    node = FindLeafNode_b(t, key);
    _nextPtr = node->nextPtr;
    if (!vlock(&node->header.version)) {
        goto restart;
    }

    if (_nextPtr != NULL && _nextPtr != node->nextPtr) {
        vunlock(&node->header.version);
        goto restart;
    }

    _sort = node->header.sort;

    if (bloom_maybe_contains(&node->header.filter, key)) {
        int left, right, mid;
        if (_sort == 3) {
            _bitmap = node->header.bitmap;
            for (i = 0; i < 3; i++) {
                if (_bitmap & (1UL << i) && node->right_entries[WRITER_BUFFER_INDEX + i].key == key) {
                    // node->right_entries[WRITER_BUFFER_INDEX + i].ptr = value;
                    // clflush(&node->right_entries[WRITER_BUFFER_INDEX + i], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
            // 二分查找左半有序区
            left = 0;
            right = node->header.left_index - 1;
            while (left <= right) {
                mid = left + (right - left) / 2;
                if (node->left_entries[mid].key > key) {
                    right = mid - 1;
                } else if (node->left_entries[mid].key < key) {
                    left = mid + 1;
                } else {
                    // node->left_entries[mid].ptr = value;
                    // clflush(&node->left_entries[mid], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
            // 扫描右半区，可能未完全有序，线性扫描
            _right_index = node->header.right_index;
            for (i = 0; i < _right_index; i++) {
                if (node->right_entries[i].key == key) {
                    // node->right_entries[i].ptr = value;
                    // clflush(&node->right_entries[i], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
        } else if (_sort == 0) {
            _bitmap = node->header.bitmap;
            for (i = 0; i < 3; i++) {
                if (_bitmap & (1UL << i) && node->right_entries[WRITER_BUFFER_INDEX + i].key == key) {
                    // node->right_entries[i].ptr = value;
                    // clflush(&node->right_entries[i], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
            // 扫描左半区，可能未完全有序，线性扫描
            if (node->header.local_left_sorted == 1) {
                left = 0;
                right = node->header.left_index - 1;
                while (left <= right) {
                    mid = left + (right - left) / 2;
                    if (node->left_entries[mid].key > key) {
                        right = mid - 1;
                    } else if (node->left_entries[mid].key < key) {
                        left = mid + 1;
                    } else {
                        // node->left_entries[mid].ptr = value;
                        // clflush(&node->left_entries[mid], ENTRY_SIZE);
                        vunlock(&node->header.version);
                        return;
                    }
                }
            } else {
                _left_index = node->header.left_index;
                for (i = 0; i < _left_index; i++) {
                    if (node->left_entries[i].key == key) {
                        // node->left_entries[i].ptr = value;
                        // clflush(&node->left_entries[i], ENTRY_SIZE);
                        vunlock(&node->header.version);
                        return;
                    }
                }
            }
            // 扫描右半区，可能未完全有序，线性扫描
            _right_index = node->header.right_index;
            for (i = 0; i < _right_index; i++) {
                if (node->right_entries[i].key == key) {
                    // node->right_entries[i].ptr = value;
                    // clflush(&node->right_entries[i], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
        } else {
            // 二分查找左右半有序区
            left = 0;
            right = HALF_SIZE - 1;
            while (left <= right) {
                mid = left + (right - left) / 2;
                if (node->left_entries[mid].key > key) {
                    right = mid - 1;
                } else if (node->left_entries[mid].key < key) {
                    left = mid + 1;
                } else {
                    // node->left_entries[mid].ptr = value;
                    // clflush(&node->left_entries[mid], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
            left = 0;
            right = HALF_SIZE - 1;
            while (left <= right) {
                mid = left + (right - left) / 2;
                if (node->right_entries[mid].key > key) {
                    right = mid - 1;
                } else if (node->right_entries[mid].key < key) {
                    left = mid + 1;
                } else {
                    // node->right_entries[mid].ptr = value;
                    // clflush(&node->right_entries[mid], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
        }
    }

    if (_sort != 4) {
        DirectInsertLeaf(t, node, key, value, mylog);
        vunlock(&node->header.version);
        return;
    } else {
        leafNode* splitNode = SplitLeaf(node);
        unsigned long minKey = splitNode->header.left_index != 0 ? splitNode->left_entries[0].key : splitNode->right_entries[0].key;
        if (key < minKey) {
            DirectInsertLeaf(t, node, key, value, mylog);
        } else {
            DirectInsertLeaf(t, splitNode, key, value, mylog);
        }
        AddInode(t, node, minKey, splitNode, t->height, true);
        vunlock(&node->header.version);
        vunlock(&splitNode->header.version);
        return;
    }
}

void Insert_t(tree* t, uint64_t ii, unsigned long key, void* value, LOG* mylog) {
    leafNode *node, *_nextPtr;
    int i, _bitmap, _sort, _left_index, _right_index;

restart:
    node = FindLeafNode_t(t, key);
    _nextPtr = node->nextPtr;
    if (!vlock(&node->header.version)) {
        goto restart;
    }

    if (_nextPtr != NULL && _nextPtr != node->nextPtr) {
        vunlock(&node->header.version);
        goto restart;
    }

    _sort = node->header.sort;

    if (bloom_maybe_contains(&node->header.filter, key)) {
        // printf("bloom filter contains key = %ld\n", key);
        // 状态3: 左半区写满且有序 + 右半区无序 + 写缓冲区有数据
        if (_sort == 3) {
            _bitmap = node->header.bitmap;
            _right_index = node->header.right_index;
            for (i = 0; i < 3; i++) {
                if (_bitmap & (1UL << i) && node->right_entries[WRITER_BUFFER_INDEX + i].key == key) {
                    // node->right_entries[WRITER_BUFFER_INDEX + i].ptr = value;
                    // clflush(&node->right_entries[WRITER_BUFFER_INDEX + i], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
            // 扫描右半区，可能未完全有序，线性扫描
            for (i = 0; i < _right_index; i++) {
                if (node->right_entries[i].key == key) {
                    // node->right_entries[i].ptr = value;
                    // clflush(&node->right_entries[i], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
            // 扫描左半有序区
            for (i = 0; i < HALF_SIZE; i++) {
                if (node->left_entries[i].key <= key) {
                    if (node->left_entries[i].key == key) {
                        // node->left_entries[i].ptr = value;
                        // clflush(&node->left_entries[i], ENTRY_SIZE);
                        vunlock(&node->header.version);
                        return;
                    }
                } else {
                    break;
                }
            }
        }
        // 状态0: 左右分区均未完全排序 + 写缓冲区有数据
        else if (_sort == 0) {
            _bitmap = node->header.bitmap;
            _left_index = node->header.left_index;
            _right_index = node->header.right_index;
            for (i = 0; i < 3; i++) {
                if (_bitmap & (1UL << i) && node->right_entries[WRITER_BUFFER_INDEX + i].key == key) {
                    // node->right_entries[i].ptr = value;
                    // clflush(&node->right_entries[i], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
            // 扫描右半区，可能未完全有序，线性扫描
            for (i = 0; i < _right_index; i++) {
                if (node->right_entries[i].key == key) {
                    node->right_entries[i].ptr = value;
                    // clflush(&node->right_entries[i], ENTRY_SIZE);
                    // vunlock(&node->header.version);
                    return;
                }
            }
            // 扫描左半区，可能未完全有序，线性扫描
            for (i = 0; i < _left_index; i++) {
                if (node->left_entries[i].key == key) {
                    // node->left_entries[i].ptr = value;
                    // clflush(&node->left_entries[i], ENTRY_SIZE);
                    vunlock(&node->header.version);
                    return;
                }
            }
        }
        // 状态4: 左右分区均已排序 + 写缓冲区有数据
        else {
            // 扫描左半有序区
            for (i = 0; i < HALF_SIZE; i++) {
                if (node->left_entries[i].key <= key) {
                    if (node->left_entries[i].key == key) {
                        // node->left_entries[i].ptr = value;
                        // clflush(&node->left_entries[i], ENTRY_SIZE);
                        vunlock(&node->header.version);
                        return;
                    }
                } else {
                    break;
                }
            }
            // 扫描右半有序区
            for (i = 0; i < HALF_SIZE; i++) {
                if (node->right_entries[i].key <= key) {
                    if (node->right_entries[i].key == key) {
                        // node->right_entries[i].ptr = value;
                        // clflush(&node->right_entries[i], ENTRY_SIZE);
                        vunlock(&node->header.version);
                        return;
                    }
                } else {
                    break;
                }
            }
        }
    }

    if (_sort != 4) {
        DirectInsertLeaf(t, node, key, value, mylog);
        vunlock(&node->header.version);
        return;
    } else {
        leafNode* splitNode = SplitLeaf(node);
        unsigned long minKey = splitNode->header.left_index != 0 ? splitNode->left_entries[0].key : splitNode->right_entries[0].key;
        if (key < minKey) {
            DirectInsertLeaf(t, node, key, value, mylog);
        } else {
            DirectInsertLeaf(t, splitNode, key, value, mylog);
        }
        AddInode(t, node, minKey, splitNode, t->height, false);
        vunlock(&node->header.version);
        vunlock(&splitNode->header.version);
        return;
    }
}

void DirectInsertLeaf(tree* t, leafNode* node, unsigned long key, void* value, LOG* mylog) {
    int i, ss, insert_num;
    int _left_index = node->header.left_index, _right_index = node->header.right_index;

    if (lazyfield_count(node->header.bitmap) < 3) {
        for (ss = 0; ss < 3; ss++) {
            if (comparebitmap(node->header.bitmap, ss) == 0) {
                // printf("写缓冲区槽位%d为空\n", ss);
                insert_num = WRITER_BUFFER_INDEX + ss;
                node->right_entries[insert_num].key = key;
                node->right_entries[insert_num].ptr = value;
                node->header.bitmap |= 1UL << ss;
                bloom_insert(&node->header.filter, key);
                if (node->header.right_index != WRITER_BUFFER_INDEX || ss != 2) {
                    clflush(&node->right_entries[WRITER_BUFFER_INDEX], CACHE_LINE_SIZE);
                    return;
                } else {
                    if (_left_index == 0) {
                        SortRightToLeft(t, node);
                    } else {
                        SortRight(t, node, mylog);
                    }
                    return;
                }
            }
        }
    } else if (node->header.sort == 0) {
        if (_left_index == 0) {
            // 如果左半部分没有数据先把右半部分写满
            if (_right_index < WRITER_BUFFER_INDEX - 3) {
                // printf("迁移到右半部分\n");
                int entry_num = _right_index + WRITER_BUFFER_ENTRY_NUM;
                memcpy(&node->right_entries[_right_index], &node->right_entries[WRITER_BUFFER_INDEX], WRITER_BUFFER_ENTRY_NUM * ENTRY_SIZE);
                node->right_entries[entry_num].key = key;
                node->right_entries[entry_num].ptr = value;
                entry_num++;
                clflush(&node->right_entries[_right_index], CACHE_LINE_SIZE);
                node->header.bitmap = 0;
                node->header.right_index = entry_num;
                node->right_lock = entry_num;
                bloom_insert(&node->header.filter, key);
                clflush(&node->header, ENTRY_SIZE);
                return;
            } else {
                // printf("直接写右半部分\n");
                node->right_entries[_right_index].key = key;
                node->right_entries[_right_index].ptr = value;
                clflush(&node->right_entries[_right_index], ENTRY_SIZE);
                _right_index++;
                node->header.right_index = _right_index;
                node->right_lock = _right_index;
                bloom_insert(&node->header.filter, key);
                if (_right_index == WRITER_BUFFER_INDEX) {
                    SortRightToLeft(t, node);
                } else {
                    clflush(&node->header, ENTRY_SIZE);
                }
                return;
            }
        } else if (_left_index < HALF_SIZE - 3) {
            // printf("迁移到左半部分\n");
            int entry_num = _left_index + WRITER_BUFFER_ENTRY_NUM;
            memcpy(&node->left_entries[_left_index], &node->right_entries[WRITER_BUFFER_INDEX], WRITER_BUFFER_ENTRY_NUM * ENTRY_SIZE);
            node->left_entries[entry_num].key = key;
            node->left_entries[entry_num].ptr = value;
            entry_num++;
            clflush(&node->left_entries[_left_index], CACHE_LINE_SIZE);
            node->header.bitmap = 0;
            node->header.left_index = entry_num;
            node->header.local_left_sorted = 0;
            node->left_lock = entry_num;
            bloom_insert(&node->header.filter, key);
            if (entry_num == HALF_SIZE) {
                SortLeft(t, node, mylog);
            } else {
                clflush(&node->header, ENTRY_SIZE);
            }
            return;
        } else {
            bool direct_insert_left = false;
            uint8_t _local_left_sorted = node->header.local_left_sorted;
            unsigned long last_left_key = node->left_entries[_left_index - 1].key;
            if (_right_index < WRITER_BUFFER_INDEX) {
                if (_local_left_sorted == 1 && key > last_left_key) {
                    direct_insert_left = true;
                } else if (_local_left_sorted == 0) {
                    direct_insert_left = true;
                } else {
                    direct_insert_left = false;
                }
            } else {
                if (_local_left_sorted == 1 && key < last_left_key) {
                    node->header.local_left_sorted = 0;
                }
                direct_insert_left = true;
            }

            if (direct_insert_left) {
                node->left_entries[_left_index].key = key;
                node->left_entries[_left_index].ptr = value;
                clflush(&node->left_entries[_left_index], ENTRY_SIZE);
                _left_index++;
                node->header.left_index = _left_index;
                node->left_lock = _left_index;
                bloom_insert(&node->header.filter, key);
                if (_left_index == HALF_SIZE) {
                    if (node->header.local_left_sorted == 1) {
                        node->header.sort = (_right_index == WRITER_BUFFER_INDEX && node->header.bitmap == 7) ? 4 : 3;
                        clflush(&node->header, ENTRY_SIZE);
                    } else {
                        SortLeft(t, node, mylog);
                    }
                } else {
                    clflush(&node->header, ENTRY_SIZE);
                }
                return;
            } else {
                node->right_entries[_right_index].key = key;
                node->right_entries[_right_index].ptr = value;
                clflush(&node->right_entries[_right_index], ENTRY_SIZE);
                _right_index++;
                node->header.right_index = _right_index;
                node->right_lock = _right_index;
                bloom_insert(&node->header.filter, key);
                if (_right_index == WRITER_BUFFER_INDEX) {
                    SortRight(t, node, mylog);
                } else {
                    clflush(&node->header, ENTRY_SIZE);
                }
                return;
            }
        }
    } else {
        if (_right_index < WRITER_BUFFER_INDEX - 3) {
            // printf("迁移到右半部分\n");
            int entry_num = _right_index + WRITER_BUFFER_ENTRY_NUM;
            memcpy(&node->right_entries[_right_index], &node->right_entries[WRITER_BUFFER_INDEX], WRITER_BUFFER_ENTRY_NUM * ENTRY_SIZE);
            node->right_entries[entry_num].key = key;
            node->right_entries[entry_num].ptr = value;
            entry_num++;
            clflush(&node->right_entries[_right_index], CACHE_LINE_SIZE);
            node->header.bitmap = 0;
            node->header.right_index = entry_num;
            node->right_lock = entry_num;
            bloom_insert(&node->header.filter, key);
            clflush(&node->header, ENTRY_SIZE);
            return;
        } else {
            // printf("直接写右半部分\n");
            node->right_entries[_right_index].key = key;
            node->right_entries[_right_index].ptr = value;
            clflush(&node->right_entries[_right_index], ENTRY_SIZE);
            _right_index++;
            node->header.right_index = _right_index;
            node->right_lock = _right_index;
            bloom_insert(&node->header.filter, key);
            if (_right_index == WRITER_BUFFER_INDEX) {
                SortRight(t, node, mylog);
            } else {
                clflush(&node->header, ENTRY_SIZE);
            }
            return;
        }
    }
}

void SortRightToLeft(tree* t, leafNode* node) {
    sortrighttoleftnum++;

righttoleftrestart:
    entry sorted_entry[HALF_SIZE];

    memcpy(sorted_entry, node->right_entries, HALF_SIZE * ENTRY_SIZE);
    QuickSort(sorted_entry, 0, HALF_SIZE - 1);
    memcpy(node->left_entries, sorted_entry, HALF_SIZE * ENTRY_SIZE);
    node->right_lock = 0;
    node->left_lock = HALF_SIZE;
    node->header.sort = 3;
    node->header.left_index = HALF_SIZE;
    node->header.right_index = 0;
    node->header.bitmap = 0;
    node->header.min = 0;
    node->header.local_left_sorted = 1;

    clflush(&node->left_entries, HALF_SIZE * ENTRY_SIZE);
    clflush(&node->header, ENTRY_SIZE);
}

void SortLeft(tree* t, leafNode* node, LOG* mylog) {
    sortleftnum++;

leftrestart:
    add_entry_to_log(mylog, node, node->left_entries, 0, HALF_SIZE);
    entry sorted_entry[HALF_SIZE];

    memcpy(sorted_entry, node->left_entries, HALF_SIZE * ENTRY_SIZE);
    QuickSort(sorted_entry, 0, HALF_SIZE - 1);
    node->left_lock = 0;
    memcpy(node->left_entries, sorted_entry, HALF_SIZE * ENTRY_SIZE);
    node->left_lock = HALF_SIZE;
    node->header.sort = (node->header.right_index == WRITER_BUFFER_INDEX && node->header.bitmap == 7) ? 4 : 3;
    node->header.local_left_sorted = 1;

    clflush(&node->left_entries, HALF_SIZE * ENTRY_SIZE);
    clflush(&node->header, ENTRY_SIZE);
}

void SortRight(tree* t, leafNode* node, LOG* mylog) {
    sortrightnum++;

rightrestart:
    add_entry_to_log(mylog, node, node->right_entries, 1, HALF_SIZE);
    entry sorted_entry[HALF_SIZE];

    memcpy(sorted_entry, node->right_entries, HALF_SIZE * ENTRY_SIZE);
    QuickSort(sorted_entry, 0, HALF_SIZE - 1);
    node->right_lock = 0;
    memcpy(node->right_entries, sorted_entry, HALF_SIZE * ENTRY_SIZE);
    node->right_lock = HALF_SIZE;
    node->header.sort = (node->header.left_index == HALF_SIZE) ? 4 : 0;

    clflush(node->right_entries, PM_BLOCK_SIZE);
}

leafNode* SplitLeaf(leafNode* node) {
    splitnum++;

    unsigned long leftMid = node->left_entries[HALF_SIZE / 2].key;
    unsigned long rightMid = node->right_entries[HALF_SIZE / 2].key;
    unsigned long mid = (leftMid + rightMid) / 2;

    int curLeftIndex = GetMidLocation(node->left_entries, mid, 0, HALF_SIZE - 1);
    int curRightIndex = GetMidLocation(node->right_entries, mid, 0, HALF_SIZE - 1);
    int appendLocation = 0, migNum = 0;
    uint8_t bitmap = 7;
    leafNode* splitNode = allocLeafNode();
    vlock(&splitNode->header.version);

    if (curLeftIndex != -1 && curRightIndex != -1) {
        // printf("左右半区都有 mid\n");
        node->left_lock = curLeftIndex;
        node->right_lock = curRightIndex >= WRITER_BUFFER_INDEX ? WRITER_BUFFER_INDEX : curRightIndex;
        migNum = NODE_SIZE - curLeftIndex - curRightIndex;
        if (migNum >= HALF_SIZE) {
            // printf("全部迁移到新节点的左半区，剩余的迁移到新节点的右半区, migNum = %d\n", migNum);
            int appendLocationLeft = 0;
            int appendLocationRight = 0;
            for (int i = curRightIndex; i < HALF_SIZE; i++) {
                if (i >= WRITER_BUFFER_INDEX) {
                    bitmap &= ~(1UL << (i - WRITER_BUFFER_INDEX));
                }
            }
            while (curLeftIndex < HALF_SIZE && curRightIndex < HALF_SIZE) {
                if (node->left_entries[curLeftIndex].key < node->right_entries[curRightIndex].key) {
                    if (appendLocationLeft < HALF_SIZE) {
                        splitNode->left_entries[appendLocationLeft++] = node->left_entries[curLeftIndex++];
                    } else {
                        splitNode->right_entries[appendLocationRight++] = node->left_entries[curLeftIndex++];
                    }
                } else {
                    if (appendLocationLeft < HALF_SIZE) {
                        splitNode->left_entries[appendLocationLeft++] = node->right_entries[curRightIndex++];
                    } else {
                        splitNode->right_entries[appendLocationRight++] = node->right_entries[curRightIndex++];
                    }
                }
            }
            while (curLeftIndex < HALF_SIZE) {
                if (appendLocationLeft < HALF_SIZE) {
                    splitNode->left_entries[appendLocationLeft++] = node->left_entries[curLeftIndex++];
                } else {
                    splitNode->right_entries[appendLocationRight++] = node->left_entries[curLeftIndex++];
                }
            }
            while (curRightIndex < HALF_SIZE) {
                if (appendLocationLeft < HALF_SIZE) {
                    splitNode->left_entries[appendLocationLeft++] = node->right_entries[curRightIndex++];
                } else {
                    splitNode->right_entries[appendLocationRight++] = node->right_entries[curRightIndex++];
                }
            }
            for (int i = 0; i < appendLocationLeft; i++) {
                bloom_insert(&splitNode->header.filter, splitNode->left_entries[i].key);
            }
            for (int i = 0; i < appendLocationRight; i++) {
                bloom_insert(&splitNode->header.filter, splitNode->right_entries[i].key);
            }
            splitNode->header.sort = 3;
            splitNode->header.left_index = HALF_SIZE;
            splitNode->header.right_index = appendLocationRight;
            splitNode->header.local_left_sorted = 1;
            splitNode->nextPtr = node->nextPtr;
            splitNode->left_lock = HALF_SIZE;
            splitNode->right_lock = appendLocationRight;
            clflush(splitNode, PM_BLOCK_SIZE + appendLocationRight * ENTRY_SIZE);
            clflush(&splitNode->header, ENTRY_SIZE);
            node->header.left_index = node->left_lock;
            node->header.right_index = node->right_lock;
            node->header.bitmap = bitmap;
            node->header.sort = 0;
            if (node->header.left_index == 0) {
                node->header.local_left_sorted = 0;
            }
            clflush(&node->header, ENTRY_SIZE);
            node->nextPtr = splitNode;
            clflush(&node->nextPtr, 8);
            return splitNode;
        } else {
            // printf("全部迁移到新节点的右半区, migNum = %d\n", migNum);
            for (int i = curRightIndex; i < HALF_SIZE; i++) {
                if (i >= WRITER_BUFFER_INDEX) {
                    bitmap &= ~(1UL << (i - WRITER_BUFFER_INDEX));
                }
            }
            while (curLeftIndex < HALF_SIZE && curRightIndex < HALF_SIZE) {
                if (node->left_entries[curLeftIndex].key < node->right_entries[curRightIndex].key) {
                    splitNode->right_entries[appendLocation++] = node->left_entries[curLeftIndex++];
                } else {
                    splitNode->right_entries[appendLocation++] = node->right_entries[curRightIndex++];
                }
            }
            if (curLeftIndex == HALF_SIZE) {
                memcpy(&splitNode->right_entries[appendLocation], &node->right_entries[curRightIndex], (HALF_SIZE - curRightIndex) * ENTRY_SIZE);
            } else if (curRightIndex == HALF_SIZE) {
                memcpy(&splitNode->right_entries[appendLocation], &node->left_entries[curLeftIndex], (HALF_SIZE - curLeftIndex) * ENTRY_SIZE);
            }
            for (int i = 0; i < migNum; i++) {
                bloom_insert(&splitNode->header.filter, splitNode->right_entries[i].key);
                if (i >= WRITER_BUFFER_INDEX) {
                    splitNode->header.bitmap |= 1UL << (i - WRITER_BUFFER_INDEX);
                }
            }
            splitNode->header.sort = 0;
            splitNode->header.min = 1;
            splitNode->header.right_index = migNum >= WRITER_BUFFER_INDEX ? WRITER_BUFFER_INDEX : migNum;
            splitNode->nextPtr = node->nextPtr;
            splitNode->right_lock = migNum >= WRITER_BUFFER_INDEX ? WRITER_BUFFER_INDEX : migNum;
            clflush(splitNode->right_entries, migNum * ENTRY_SIZE);
            clflush(&splitNode->header, ENTRY_SIZE);
            clflush(&splitNode->nextPtr, 8);
            node->header.bitmap = bitmap;
            node->header.sort = 0;
            node->header.left_index = node->left_lock;
            node->header.right_index = node->right_lock;
            clflush(&node->header, ENTRY_SIZE);
            node->nextPtr = splitNode;
            clflush(&node->nextPtr, 8);
            return splitNode;
        }
    }
    // 左半区全部 < mid，保留在原节点；右半区部分/全部移入新节点
    else if (curLeftIndex == -1) {
        // printf("左半区全部 < mid，保留在原节点；右半区部分/全部移入新节点\n");
        node->left_lock = HALF_SIZE;
        node->right_lock = curRightIndex >= WRITER_BUFFER_INDEX ? WRITER_BUFFER_INDEX : curRightIndex;
        if (curRightIndex == 0) {
            // printf("左半区全部 < mid, 迁移右半区所有数据到新节点的左半区\n");
            memcpy(splitNode->left_entries, node->right_entries, HALF_SIZE * ENTRY_SIZE);
            for (int i = 0; i < HALF_SIZE; i++) {
                bloom_insert(&splitNode->header.filter, splitNode->left_entries[i].key);
            }
            splitNode->header.sort = 3;
            splitNode->header.left_index = HALF_SIZE;
            splitNode->header.local_left_sorted = 1;
            splitNode->nextPtr = node->nextPtr;
            splitNode->left_lock = HALF_SIZE;
            clflush(splitNode, PM_BLOCK_SIZE);
            clflush(&splitNode->header, ENTRY_SIZE);
            node->header.sort = 3;
            node->header.bitmap = 0;
            node->header.right_index = curRightIndex;
            clflush(&node->header, ENTRY_SIZE);
            node->nextPtr = splitNode;
            clflush(&node->nextPtr, 8);
            return splitNode;
        } else {
            migNum = HALF_SIZE - curRightIndex;
            // printf("左半区全部 < mid, 迁移右半区部分数据到新节点的右半区, migNum = %d\n", migNum);
            memcpy(splitNode->right_entries, &node->right_entries[curRightIndex], migNum * ENTRY_SIZE);
            for (int i = 0; i < migNum; i++) {
                bloom_insert(&splitNode->header.filter, splitNode->right_entries[i].key);
                if (i >= WRITER_BUFFER_INDEX) {
                    splitNode->header.bitmap |= 1UL << (i - WRITER_BUFFER_INDEX);
                    bitmap &= ~(1UL << (i - WRITER_BUFFER_INDEX));
                }
            }
            splitNode->header.sort = 0;
            splitNode->header.min = 1;
            splitNode->header.right_index = migNum >= WRITER_BUFFER_INDEX ? WRITER_BUFFER_INDEX : migNum;
            splitNode->nextPtr = node->nextPtr;
            splitNode->right_lock = migNum >= WRITER_BUFFER_INDEX ? WRITER_BUFFER_INDEX : migNum;
            clflush(splitNode->right_entries, migNum * ENTRY_SIZE);
            clflush(&splitNode->header, ENTRY_SIZE);
            clflush(&splitNode->nextPtr, 8);
            node->header.sort = 3;
            node->header.bitmap = 0;
            node->header.right_index = node->right_lock;
            clflush(&node->header, ENTRY_SIZE);
            node->nextPtr = splitNode;
            clflush(&node->nextPtr, 8);
            return splitNode;
        }
    }
    // 右半区全部 < mid，保留在原节点；左半区移入新节点
    else if (curRightIndex == -1) {
        node->left_lock = curLeftIndex;
        node->right_lock = HALF_SIZE;
        if (curLeftIndex == 0) {
            // printf("右半区全部 < mid, 迁移左边所有数据到新节点的左半区\n");
            memcpy(splitNode->left_entries, node->left_entries, HALF_SIZE * ENTRY_SIZE);
            for (int i = 0; i < HALF_SIZE; i++) {
                bloom_insert(&splitNode->header.filter, splitNode->left_entries[i].key);
            }
            splitNode->header.sort = 3;
            splitNode->header.left_index = HALF_SIZE;
            splitNode->header.local_left_sorted = 1;
            splitNode->nextPtr = node->nextPtr;
            splitNode->left_lock = HALF_SIZE;
            clflush(splitNode, PM_BLOCK_SIZE);
            clflush(&splitNode->header, ENTRY_SIZE);
            node->header.sort = 0;
            node->header.left_index = curLeftIndex;
            node->header.local_left_sorted = 0;
            clflush(&node->header, ENTRY_SIZE);
            node->nextPtr = splitNode;
            clflush(&node->nextPtr, 8);
            return splitNode;
        } else {
            migNum = HALF_SIZE - curLeftIndex;
            // printf("右半区全部 < mid, 迁移左边部分数据到新节点的右半区, migNum = %d\n", migNum);
            memcpy(splitNode->right_entries, &node->left_entries[curLeftIndex], migNum * ENTRY_SIZE);
            for (int i = 0; i < migNum; i++) {
                bloom_insert(&splitNode->header.filter, splitNode->right_entries[i].key);
                if (i >= WRITER_BUFFER_INDEX) {
                    splitNode->header.bitmap |= 1UL << (i - WRITER_BUFFER_INDEX);
                }
            }
            splitNode->header.sort = 0;
            splitNode->header.min = 1;
            splitNode->header.right_index = migNum >= WRITER_BUFFER_INDEX ? WRITER_BUFFER_INDEX : migNum;
            splitNode->nextPtr = node->nextPtr;
            splitNode->right_lock = migNum >= WRITER_BUFFER_INDEX ? WRITER_BUFFER_INDEX : migNum;
            clflush(splitNode->right_entries, migNum * ENTRY_SIZE);
            clflush(&splitNode->header, ENTRY_SIZE);
            clflush(&splitNode->nextPtr, 8);
            node->header.sort = 0;
            node->header.left_index = curLeftIndex;
            clflush(&node->header, ENTRY_SIZE);
            node->nextPtr = splitNode;
            clflush(&node->nextPtr, 8);
            return splitNode;
        }
    }

    return NULL;
}

int GetMidLocation(entry entries[], unsigned long key, int left, int right) {
    int result = -1;
    while (left <= right) {
        int mid = left + (right - left) / 2;
        if (entries[mid].key > key) {
            result = mid;
            right = mid - 1;
        } else if (entries[mid].key < key) {
            left = mid + 1;
        } else {
            return mid;
        }
    }
    return result;
}

void AddInode(tree* t, void* currentNode, unsigned long key, void* splitNode, unsigned int height, bool method) {
    innerNode* iNode;
    int i, _num, level;
restart:
    if (height == 1) {
        innerNode* newRoot = allocInnerNode();
        setNewRoot(newRoot, currentNode, key, splitNode);
        setRoot(t, newRoot);
        return;
    }
    if (method) {
        iNode = FindInnerNode_b(t, key, height);
    } else {
        iNode = FindInnerNode_t(t, key, height);
    }
    if (!vlock(&iNode->version)) {
        goto restart;
    }
    _num = iNode->num;
    if (_num < NODE_SIZE) {
        int hk = _num;
        for (; hk > 0; hk--) {
            if (iNode->entries[hk - 1].key < key) {
                break;
            }
            iNode->entries[hk] = iNode->entries[hk - 1];
        }
        iNode->entries[hk].key = key;
        iNode->entries[hk].ptr = splitNode;
        iNode->num = _num + 1;
        clflush(&iNode->entries[hk], (_num + 1 - hk) * ENTRY_SIZE);
        clflush(&iNode->num, sizeof(iNode->num));
        vunlock(&iNode->version);
        return;
    }
    InodeSplit(t, iNode, key, splitNode, height, method);
}

void InodeSplit(tree* t, innerNode* iNode, unsigned long key, void* node, unsigned int height, bool method) {
    innerNode* newNode = allocInnerNode();
    vlock(&newNode->version);
    newNode->nextPtr = iNode->nextPtr;
    memcpy(newNode->entries, &iNode->entries[MID_NODE_SIZE], MID_NODE_SIZE * ENTRY_SIZE);
    int i;
    entry _entry;
    _entry.key = key;
    _entry.ptr = node;
    if (key >= newNode->entries[0].key) {
        for (i = MID_NODE_SIZE; i > 0; i--) {
            if (newNode->entries[i - 1].key < key) {
                newNode->entries[i] = _entry;
                break;
            } else {
                newNode->entries[i] = newNode->entries[i - 1];
                if (i == 1) {
                    newNode->entries[i - 1] = _entry;
                    break;
                }
            }
        }
        newNode->num = MID_NODE_SIZE + 1;
        delclflushmore(newNode, &(newNode->entries[newNode->num - 1]));
        iNode->num = MID_NODE_SIZE;
        iNode->nextPtr = newNode;
        clflush(iNode, CACHE_LINE_SIZE);
    } else {
        for (i = MID_NODE_SIZE; i > 0; i--) {
            if (iNode->entries[i - 1].key < key) {
                iNode->entries[i] = _entry;
                break;
            } else {
                iNode->entries[i] = iNode->entries[i - 1];
                if (i == 1) {
                    iNode->entries[i - 1] = _entry;
                    break;
                }
            }
        }
        newNode->num = MID_NODE_SIZE;
        delclflushmore(newNode, &(newNode->entries[newNode->num - 1]));
        iNode->num = MID_NODE_SIZE + 1;
        iNode->nextPtr = newNode;
        delclflushmore(iNode, &(iNode->entries[iNode->num - 1]));
    }
    AddInode(t, iNode, newNode->entries[0].key, newNode, height - 1, method);
    vunlock(&iNode->version);
    vunlock(&newNode->version);
    return;
}

void Delete(tree* t, unsigned long key, bool method) {
    leafNode* node;
    int i, _left_index, _right_index, _sort, _bitmap;

restart:
    if (method) {
        node = FindLeafNode_b(t, key);
    } else {
        node = FindLeafNode_t(t, key);
    }
    if (!vlock(&node->header.version)) {
        goto restart;
    }
    bool flushed_entry = false, flushed_header = false;

    // 用于记录被删除元素所在的数组和索引，以便后续 clflush
    entry* target_array = NULL;
    int target_idx = -1;
    _sort = node->header.sort;
    _bitmap = node->header.bitmap;

    for (i = 0; i < 3; i++) {
        if (_bitmap & (1UL << i) && node->right_entries[WRITER_BUFFER_INDEX + i].key == key) {
            node->header.bitmap &= ~(1UL << i);
            flushed_header = true;
            goto deleted;
        }
    }
    _right_index = node->header.right_index;
    for (i = 0; i < _right_index; i++) {
        if (node->right_entries[i].key == key) {
            node->right_lock = i;
            if (i != _right_index - 1) {
                node->right_entries[i] = node->right_entries[_right_index - 1];
                flushed_entry = true;
                target_array = node->right_entries;
                target_idx = i;
            }
            node->header.right_index--;
            node->right_lock = node->header.right_index;
            if (_sort == 4)
                node->header.sort = 3;
            flushed_header = true;
            goto deleted;
        }
    }
    // _left_index = (_sort == 0) ? node->header.left_index : HALF_SIZE;
    _left_index = node->header.left_index;
    for (i = 0; i < _left_index; i++) {
        if (node->left_entries[i].key == key) {
            if (i == 0 && !node->header.min) {
                node->header.min = 1;
                flushed_header = true;
                goto deleted;
            } else if (i == 0) {
                vunlock(&node->header.version);
                // falsedelete++;
                return;
            }
            node->left_lock = i;
            if (i != _left_index - 1) {
                node->left_entries[i] = node->left_entries[_left_index - 1];
                flushed_entry = true;
                target_array = node->left_entries;
                target_idx = i;
            }
            node->header.left_index--;
            node->left_lock = node->header.left_index;
            // if (_sort != 0)
            //     node->header.sort = 0;
            if (_sort != 0) {
                node->header.sort = 0;
                node->header.local_left_sorted = (i >= _left_index - 2) ? 1 : 0;
            } else if (i < _left_index - 2) {
                node->header.local_left_sorted = 0;
            }
            flushed_header = true;
            goto deleted;
        }
    }
    vunlock(&node->header.version);
    return;

deleted:
    if (flushed_entry)
        clflush(&target_array[target_idx], ENTRY_SIZE);
    if (flushed_header)
        clflush(&node->header, ENTRY_SIZE);
    if (node->header.left_index == 1 && node->header.min == 1 && node->header.right_index == 0 && node->header.bitmap == 0) {
        node->header.deleted = 1;
        if (t->height > 1) {
            DelINode(t, key, t->height - 1);
        }
        if (node->nextPtr != nullptr) {
            if (node->nextPtr->header.deleted) {
                if (vlock(&node->nextPtr->header.version)) {
                    if (t->root == node) {
                        t->root = node->nextPtr;
                        clflush(&t->root, 8);
                        vunlock(&node->nextPtr->header.version);
                        return;
                    } else {
                        node->nextPtr = node->nextPtr->nextPtr;
                        clflush(&node->header, ENTRY_SIZE);
                        clflush(&node->nextPtr, 8);
                        vunlock(&node->header.version);
                        return;
                    }
                }
            }
        }
        clflush(&node->header, ENTRY_SIZE);
    }

    vunlock(&node->header.version);
}

void DelINode(tree* t, unsigned long key, int height) {
    innerNode* iNode;
    int i, _num, level, flag = 0;

restart:
    iNode = (innerNode*)t->root;
    level = height;
    for (; level > 1; level--) {
        int _version = getlock(&iNode->version);
        if (_version & 1) {
            goto restart;
        }
        _num = iNode->num;
        if (key < iNode->entries[0].key) {
            if (_version != getlock(&iNode->version)) {
                goto restart;
            }
            iNode = (innerNode*)iNode->leftmostPtr;
            flag = 1;
            continue;
        }
        for (i = 1; i < _num; i++) {
            if (key < iNode->entries[i].key) {
                break;
            }
        }
        if (_version != getlock(&iNode->version)) {
            goto restart;
        }
        iNode = (innerNode*)iNode->entries[i - 1].ptr;
    }

    if (!vlock(&iNode->version)) {
        goto restart;
    }
    _num = iNode->num;
    if (_num > 0) {
        if (_num == 1 && height == 1) {
            void* temp;
            if (key < iNode->entries[0].key) {
                temp = iNode->leftmostPtr;
            } else {
                temp = iNode->entries[0].ptr;
            }
            if (t->height == 2) {
                if (!vlock(&((leafNode*)temp)->header.version)) {
                    vunlock(&iNode->version);
                    goto restart;
                }
                t->root = temp;
                t->height--;
                clflush(t, ENTRY_SIZE);
                vunlock(&iNode->version);
                vunlock(&((leafNode*)temp)->header.version);
                return;
            } else {
                if (!vlock(&(((innerNode*)temp)->version))) {
                    vunlock(&iNode->version);
                    goto restart;
                }
                t->root = temp;
                t->height--;
                clflush(t, ENTRY_SIZE);
                vunlock(&iNode->version);
                vunlock(&(((innerNode*)temp)->version));
                return;
            }
        } else {
            if (key < iNode->entries[1].key) {
                if (key < iNode->entries[0].key) {
                    iNode->leftmostPtr = iNode->entries[0].ptr;
                }
                for (int ms = 1; ms <= _num; ms++) {
                    iNode->entries[ms - 1] = iNode->entries[ms];
                }
                iNode->num = _num - 1;
                delclflushmore(iNode, &(iNode->entries[iNode->num].key));
                vunlock(&iNode->version);
                return;
            } else {
                if (key >= iNode->entries[_num - 1].key) {
                    iNode->num = _num - 1;
                    clflush(&iNode->num, sizeof(iNode->num));
                    vunlock(&iNode->version);
                    return;
                } else {
                    int bg = 0;
                    int ed = _num - 1;
                    int middl = 0;
                    while (bg <= ed) {
                        middl = (bg + ed) / 2;
                        if (iNode->entries[middl].key <= key && iNode->entries[middl + 1].key > key) {
                            for (int ms = middl; ms < _num; ms++) {
                                iNode->entries[ms] = iNode->entries[ms + 1];
                            }
                            iNode->num = _num - 1;
                            delclflushmore(&(iNode->entries[middl].key), &(iNode->entries[iNode->num - 1].key));
                            clflush(&iNode->num, sizeof(iNode->num));
                            vunlock(&iNode->version);
                            return;
                        } else {
                            if (iNode->entries[middl].key > key) {
                                ed = middl - 1;
                            } else {
                                bg = middl + 1;
                            }
                        }
                    }
                }
            }
        }
    } else {
        DelINode(t, key, height - 1);
        vunlock(&iNode->version);
    }
}
