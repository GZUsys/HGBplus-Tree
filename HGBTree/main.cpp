// #include "HGB+-Tree_OPT.h"
#include "HGB+-Tree.h"
#include "zipfian.h"
#include "zipfian_util.h"
#include "cpucounters.h"

#include <set>
#include <chrono>
#include <ctime>
#include <cassert>
#include <cmath>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <vector>
#include <string.h>
#include <stdint.h>
#include <string>
#include <thread>
#include <atomic>
#include <immintrin.h>
#include <stdbool.h>
#include <algorithm>

extern "C" {
#include <atomic_ops.h>
}

typedef uint64_t setkey_t;
typedef void* setval_t;

#define MAX_KEY ((uint64_t)(0x7fffffffffffffffULL))
#define DEFAULT_DURATION 5000
#define DEFAULT_INITIAL 100
#define DEFAULT_NB_THREADS 1
#define DEFAULT_RANGE 0x7FFFFFFF
#define DEFAULT_SEED 0
#define DEFAULT_UPDATE 100
#define DEFAULT_ALTERNATE 0
#define DEFAULT_EFFECTIV 0
#define DEFAULT_UNBALANCED 0

#define THREADPOOL_NUM_CREATE 1
#define THREADPOOL_NUM_MAX 1

#define XSTR(s) STR(s)
#define STR(s) #s

#define VAL_MIN INT_MIN
#define VAL_MAX INT_MAX
#define DETECT_LATENCY
// #define UNIFORM
#define test_num 5000000
#define test_thread 10
int initial = DEFAULT_INITIAL;
unsigned int levelmax;
uint64_t records[50000000] = {0};
uint64_t record[10][5000000] = {0};
uint64_t latency, insert_nb[10] = {0}, insert_nbs = 0;
__thread struct timespec T1[10], T2[10];
std::vector<uint64_t> buffer;
std::vector<uint64_t> sbuffer;
std::vector<long> slen;
std::vector<char> ops;
uint64_t max_key = 0;
uint64_t min_key = UINT_MAX;
int worker_thread_num = 1;
int mfencenum = 0;
int clflushnum = 0;
int splitnum = 0;
int falsedelete = 0;
int falsefind = 0;
int sortleftnum = 0;
int sortrightnum = 0;
int sortrighttoleftnum = 0;
int addlognum = 0;

void read_data_from_file(char* file, char* op_type) {
    printf("reading............ %s\n", file);
    long count = 0;

    FILE* fp = fopen(file, "r");
    if (fp == NULL) {
        exit(-1);
    }
    buffer.clear();
    ops.clear();
    slen.clear();
    int i = 0;
    while (1) {
        unsigned long long key;
        count = fscanf(fp, "%llu\n", &key);
        if (i++ < 50) {
            printf("Load key[%d] = %llu\n", i - 1, key);
        }
        if (count != 1) {
            break;
        }
        if (key < min_key)
            min_key = key;
        if (key > max_key)
            max_key = key;
        buffer.push_back(key);
        ops.push_back(op_type[0]);
        slen.push_back(0);
    }
    fclose(fp);
    // std::sort(buffer.begin(), buffer.end());
    printf("......................................\n");
    printf("file closed\n");
}

void scan_data_from_file(char* file) {
    printf("reading............ %s\n", file);

    long count = 0;
    FILE* fp = fopen(file, "r");
    if (fp == NULL) {
        exit(-1);
    }
    buffer.clear();
    ops.clear();
    slen.clear();
    int i = 0;
    while (1) {
        char str[100];
        char* p;
        count = fscanf(fp, "%s\n", str);
        if (i++ < 50) {
            printf("str[%d] = %s\n", i, str);
        }
        if (count != 1) {
            break;
        }
        p = strtok(str, ",");
        buffer.push_back(atoll(p));
        p = strtok(NULL, ",");
        if (p != NULL) {
            // slen.push_back(atol(p) * 500000000000);
            slen.push_back(atol(p) * 100000000000);
            if (atol(p) == 0) {
                ops.push_back('i');
            } else {
                ops.push_back('s');
            }
        } else {
            exit(-1);
        }
    }
    fclose(fp);
    printf("......................................\n");
    printf("file closed\n");
}

void ycsb_data_from_file(char* file) {
    printf("reading............ %s\n", file);
    long count = 0;

    FILE* fp = fopen(file, "r");
    if (fp == NULL) {
        exit(-1);
    }
    buffer.clear();
    ops.clear();
    slen.clear();
    int i = 0;
    while (1) {
        char str[100];
        char* p;
        count = fscanf(fp, "%s\n", str);
        if (i++ < 50) {
            printf("str[%d] = %s\n", i, str);
        }
        if (count != 1) {
            break;
        }
        p = strtok(str, ",");
        buffer.push_back(atoll(p));
        p = strtok(NULL, ",");
        if (p != NULL) {
            ops.push_back(p[0]);
        } else {
            exit(-1);
        }
        slen.push_back(0);
    }
    fclose(fp);
    printf("......................................\n");
    printf("file closed\n");
}

void reset_all_logs(tree* t) {
    LOG* logs = (LOG*)t->log_area;
    for (int i = 0; i < worker_thread_num; i++) {
        logs[i].tid = 0;
        logs[i].head = 0;
        logs[i].count = 0;
    }
}

int main(int argc, char** argv) {
    struct option long_options[] = {
      // These options don't set a flag
      {"help", no_argument, NULL, 'h'},
      {"duration", required_argument, NULL, 'd'},
      {"initial-size", required_argument, NULL, 'i'},
      {"thread-num", required_argument, NULL, 't'},
      {"range", required_argument, NULL, 'r'},
      {"seed", required_argument, NULL, 'S'},
      {"update-rate", required_argument, NULL, 'u'},
      {"unbalance", required_argument, NULL, 'U'},
      {"elasticity", required_argument, NULL, 'x'},
      {"path-file", required_argument, NULL, 'p'},
      {"ycsb", required_argument, NULL, 'y'},
      {"op_type", required_argument, NULL, 'o'},
      {NULL, 0, NULL, 0}};

    int i, c;
    long nb_threads = 1;
    char* path_name = NULL;
    char* op_type = NULL;
    bool is_ycsb, is_range;

    // 解析命令行参数
    while (1) {
        i = 0;
        c = getopt_long(argc, argv, "hAf:d:i:t:r:S:u:U:c:p:y:o:", long_options, &i);
        if (c == -1)
            break;
        if (c == 0 && long_options[i].flag == 0)
            c = long_options[i].val;
        switch (c) {
            case 0:
                break;
            case 't':
                nb_threads = atoi(optarg);
                break;
            case 'p':
                path_name = optarg;
                break;
            case 'y':
                is_ycsb = strcmp(optarg, "true") == 0;
                break;
            case 'r':
                is_range = strcmp(optarg, "true") == 0;
                break;
            case 'o':
                op_type = optarg;
                break;
            default:
                exit(1);
        }
    }

    assert(nb_threads > 0);
    auto now = std::chrono::system_clock::now();
    std::time_t now_time_t = std::chrono::system_clock::to_time_t(now);
    std::tm* local_tm = std::localtime(&now_time_t);
    printf("测试时间: %04d-%02d-%02d %02d:%02d:%02d, 测试线程数: %d\n",
           local_tm->tm_year + 1900, local_tm->tm_mon + 1, local_tm->tm_mday, local_tm->tm_hour, local_tm->tm_min, local_tm->tm_sec, nb_threads);

    // 当线程数 >= 32 时使用二分查找，否则使用遍历查找
    bool method = false;
    // bool method = true;
    if (nb_threads >= 32) {
        method = true;
    }

    // ========== 阶段1: 加载初始数据 ==========
    printf(">>> Load Phase start........... <<<\n");
    char loading_file[100];
    sprintf(loading_file, "%s", "../datafile/loadb.csv");
    read_data_from_file(loading_file, op_type);

    initial = buffer.size();
    // initial = 10000000;
    worker_thread_num = nb_threads;
    int keys_per_thread = initial / nb_threads;

    printf("Load data size: %d, worker_thread_num: %d, keys_per_thread: %d, method: %d\n", initial, worker_thread_num, keys_per_thread, method);

    tree* hgbtree = InitTree();

    LOG* main_log = &(((LOG*)hgbtree->log_area)[0]);
    main_log->tid = pthread_self();
    main_log->head = 0;
    main_log->count = 0;

    std::vector<std::thread> threads;
    threads.reserve(worker_thread_num);

    struct timeval start_time, end_time;
    uint64_t time_interval_us;

    // 测试预加载插入性能
    gettimeofday(&start_time, NULL);
    for (int ii = 0; ii < initial; ii++) {
        Insert_t(hgbtree, ii, buffer[ii], reinterpret_cast<char*>(&buffer[ii]), main_log);
    }
    // for (int kt = 0; kt < worker_thread_num; kt++) {
    //     threads.emplace_back([=]() {
    //         pthread_t tid = pthread_self();
    //         LOG* mylog = occupyLog(hgbtree, tid);
    //         if (mylog == NULL) {
    //             printf("线程 %lu 无法获取日志空间，退出！\n", tid);
    //             return;
    //         }
    //         int start = keys_per_thread * kt;
    //         int end = (kt == worker_thread_num - 1) ? initial : (start + keys_per_thread);
    //         printf("线程 %lu 开始处理 %d 到 %d 的数据\n", tid, start, end - 1);
    //         for (int ii = start; ii < end; ii++) {
    //             if (method) {
    //                 Insert_b(hgbtree, buffer[ii], reinterpret_cast<char*>(&buffer[ii]), mylog);
    //             } else {
    //                 Insert_t(hgbtree, ii, buffer[ii], reinterpret_cast<char*>(&buffer[ii]), mylog);
    //             }
    //         }
    //     });
    // }
    // for (int t = 0; t < worker_thread_num; t++)
    //     threads[t].join();
    gettimeofday(&end_time, NULL);

    time_interval_us = 1000000ULL * (end_time.tv_sec - start_time.tv_sec) + end_time.tv_usec - start_time.tv_usec;
    printf("Load Phase Insert time : %lu ns (%.6f s)\n", time_interval_us * 1000ULL, time_interval_us / 1000000.0);
    printf("Load Phase Insert avg op time : %lu ns\n", time_interval_us * 1000ULL / initial);
    printf("Load Phase Insert Throughput = %.6f Mops/sec\n", initial / (time_interval_us / 1000000.0) / 1000000.0);
    printf("Load Phase Insert clflush num : %ld; avg clflush num per op : %.2f\n", clflushnum, (double)clflushnum / initial);
    printf("Load Phase Insert mfence num : %ld; avg mfence num per op : %.2f\n", mfencenum, (double)mfencenum / initial);
    printf("Load Phase Insert split num : %ld; avg split num per op : %.2f\n", splitnum, (double)splitnum / initial);
    printf("Load Phase Insert sort left num : %ld\n", sortleftnum);
    printf("Load Phase Insert sort right num : %ld\n", sortrightnum);
    printf("Load Phase Insert sort right to left num : %ld\n", sortrighttoleftnum);
    printf("Load Phase Insert add log num : %ld\n", addlognum);
    printf("Load Phase Insert tree height : %d\n", hgbtree->height);

    std::set<void*> values = {};
    // 测试预加载查找性能
    // gettimeofday(&start_time, NULL);
    // for (int ii = 0; ii < initial; ii++) {
    //     values.insert(Lookup_t(hgbtree, buffer[ii]));
    // }
    // gettimeofday(&end_time, NULL);
    // time_interval_us = 1000000ULL * (end_time.tv_sec - start_time.tv_sec) + end_time.tv_usec - start_time.tv_usec;
    // printf("Load Phase unique keys: %d\n", values.size());
    // printf("Load Phase Read time : %lu ns (%.6f s)\n", time_interval_us * 1000ULL, time_interval_us / 1000000.0);
    // printf("Load Phase Read Throughput = %.6f Mops/sec\n", initial / (time_interval_us / 1000000.0) / 1000000.0);

    // 测试预加载范围查找性能
    // gettimeofday(&start_time, NULL);
    // RangeLookUp(hgbtree, min_key, max_key, method);
    // gettimeofday(&end_time, NULL);
    // time_interval_us = 1000000ULL * (end_time.tv_sec - start_time.tv_sec) + end_time.tv_usec - start_time.tv_usec;
    // printf("Load Phase Scan time : %lu ns (%.6f s)\n", time_interval_us * 1000ULL, time_interval_us / 1000000.0);
    // printf("Load Phase Scan Throughput = %.6f Mops/sec\n", initial / (time_interval_us / 1000000.0) / 1000000.0);

    printf(">>> Load Phase end........... <<<\n");

    // 重置统计信息并清理缓存
    clflushnum = 0;
    mfencenum = 0;
    splitnum = 0;
    sortleftnum = 0;
    sortrightnum = 0;
    sortrighttoleftnum = 0;
    addlognum = 0;
    reset_all_logs(hgbtree);
    buffer.clear();
    values.clear();
    threads.clear();
    sleep(5);

    // ========== 阶段2: YCSB 性能测试 ==========
    printf(">>> Test Phase start........... <<<\n");
    sprintf(loading_file, "%s", path_name);
    if (is_ycsb) {
        ycsb_data_from_file(loading_file);
    } else if (is_range) {
        scan_data_from_file(loading_file);
    } else {
        read_data_from_file(loading_file, op_type);
    }

    initial = buffer.size();
    // initial = 10000000;
    keys_per_thread = initial / nb_threads;
    printf("Test data size: %d, worker_thread_num: %d, keys_per_thread: %d, method: %d\n", initial, worker_thread_num, keys_per_thread, method);

    pcm::PCM* m = pcm::PCM::getInstance();
    auto status = m->program();
    pcm::SystemCounterState before_sstate = pcm::getSystemCounterState();

    gettimeofday(&start_time, NULL);

    for (int kt = 0; kt < worker_thread_num; kt++) {
        threads.emplace_back([=]() {
            pthread_t tid = pthread_self();
            LOG* mylog = occupyLog(hgbtree, tid);
            // if (mylog == NULL) {
            //     printf("线程 %lu 无法获取日志空间，退出！\n", tid);
            //     return;
            // }
            int start = keys_per_thread * kt;
            int end = (kt == worker_thread_num - 1) ? initial : (start + keys_per_thread);
            // printf("线程 %lu 开始处理 %d 到 %d 的数据\n", tid, start, end - 1);
            for (int ii = start; ii < end; ii++) {
                // printf("线程 %lu 执行操作: %c, key[%d]: %lu, scan_length: %lu\n", tid, ops[ii], ii, buffer[ii], slen[ii]);
                switch (ops[ii]) {
                    case 'r':
                        // clock_gettime(CLOCK_MONOTONIC, &T1[kt]);
                        if (method) {
                            Lookup_b(hgbtree, buffer[ii]);
                        } else {
                            Lookup_t(hgbtree, buffer[ii]);
                        }
                        // clock_gettime(CLOCK_MONOTONIC, &T2[kt]);
                        // latency = ((T2[kt].tv_sec - T1[kt].tv_sec) * 1000000000 + (T2[kt].tv_nsec - T1[kt].tv_nsec)) / 100;
                        // record[kt][latency] += 1;
                        // insert_nb[kt] += 1;
                        break;
                    case 'i':
                        // clock_gettime(CLOCK_MONOTONIC, &T1[kt]);
                        if (method) {
                            Insert_b(hgbtree, buffer[ii], reinterpret_cast<char*>(&buffer[ii]), mylog);
                        } else {
                            Insert_t(hgbtree, ii, buffer[ii], reinterpret_cast<char*>(&buffer[ii]), mylog);
                        }
                        // clock_gettime(CLOCK_MONOTONIC, &T2[kt]);
                        // latency = ((T2[kt].tv_sec - T1[kt].tv_sec) * 1000000000 + (T2[kt].tv_nsec - T1[kt].tv_nsec)) / 100;
                        // record[kt][latency] += 1;
                        // insert_nb[kt] += 1;
                        break;
                    case 'd':
                        // clock_gettime(CLOCK_MONOTONIC, &T1[kt]);
                        Delete(hgbtree, buffer[ii], method);
                        // clock_gettime(CLOCK_MONOTONIC, &T2[kt]);
                        // latency = ((T2[kt].tv_sec - T1[kt].tv_sec) * 1000000000 + (T2[kt].tv_nsec - T1[kt].tv_nsec)) / 100;
                        // record[kt][latency] += 1;
                        // insert_nb[kt] += 1;
                        break;
                    case 's':
                        // clock_gettime(CLOCK_MONOTONIC, &T1[kt]);
                        RangeLookUp(hgbtree, buffer[ii], buffer[ii] + slen[ii], method);
                        // clock_gettime(CLOCK_MONOTONIC, &T2[kt]);
                        // latency = ((T2[kt].tv_sec - T1[kt].tv_sec) * 1000000000 + (T2[kt].tv_nsec - T1[kt].tv_nsec)) / 100;
                        // record[kt][latency] += 1;
                        // insert_nb[kt] += 1;
                        break;
                    default:
                        printf("error\n");
                        break;
                }
            }
        });
    }
    for (int t = 0; t < worker_thread_num; t++)
        threads[t].join();

    gettimeofday(&end_time, NULL);

    pcm::SystemCounterState after_sstate = pcm::getSystemCounterState();
    m->cleanup(); // 停止 PCM 统计

    printf("Test Phase L3 misses (%lld number): %.6lf num/op\n",
           pcm::getL3CacheMisses(before_sstate, after_sstate), pcm::getL3CacheMisses(before_sstate, after_sstate) / (double)initial);
    printf("Test Phase L3 Cache Hits (%lld number): %.6lf num/op\n",
           pcm::getL3CacheHits(before_sstate, after_sstate), pcm::getL3CacheHits(before_sstate, after_sstate) / (double)initial);
    printf("Test Phase L3 Cache Hit Ratio: %.2f%\n", pcm::getL3CacheHitRatio(before_sstate, after_sstate) * 100);
    printf("Test Phase L3 MPKI: %.2f\n", pcm::getL3CacheMisses(before_sstate, after_sstate) / (getInstructionsRetired(before_sstate, after_sstate) / 1000.0));
    printf("Test Phase Instructions Retired: %lld\n", (long long)getInstructionsRetired(before_sstate, after_sstate)); // 总指令数
    printf("Test Phase DRAM Reads (%lld bytes): %.6lf KB/op\n",
           pcm::getBytesReadFromMC(before_sstate, after_sstate), pcm::getBytesReadFromMC(before_sstate, after_sstate) / 1024.0 / initial);
    printf("Test Phase DRAM Writes (%lld bytes): %.6lf KB/op\n",
           pcm::getBytesWrittenToMC(before_sstate, after_sstate), pcm::getBytesWrittenToMC(before_sstate, after_sstate) / 1024.0 / initial);
    printf("Test Phase PM Reads (%lld bytes): %.6lf KB/op\n",
           pcm::getBytesReadFromPMM(before_sstate, after_sstate), pcm::getBytesReadFromPMM(before_sstate, after_sstate) / 1024.0 / initial);
    printf("Test Phase PM Writes (%lld bytes): %.6lf KB/op\n",
           pcm::getBytesWrittenToPMM(before_sstate, after_sstate), pcm::getBytesWrittenToPMM(before_sstate, after_sstate) / 1024.0 / initial);

    printf("......................................\n");

    // 打印测试阶段的统计信息
    time_interval_us = 1000000ULL * (end_time.tv_sec - start_time.tv_sec) + end_time.tv_usec - start_time.tv_usec;
    printf("Test Phase %s time : %lu ns (%.6f s)\n", op_type, time_interval_us * 1000ULL, time_interval_us / 1000000.0);
    printf("Test Phase %s avg op time : %lu ns\n", op_type, time_interval_us * 1000ULL / initial);
    printf("Test Phase %s Throughput = %.6f Mops/sec\n", op_type, initial / (time_interval_us / 1000000.0) / 1000000.0);
    printf("Test Phase %s clflush num : %ld; avg clflush num per op : %.2f\n", op_type, clflushnum, (double)clflushnum / initial);
    printf("Test Phase %s mfence num : %ld; avg mfence num per op : %.2f\n", op_type, mfencenum, (double)mfencenum / initial);
    printf("Test Phase %s split num : %ld; avg split num per op : %.2f\n", op_type, splitnum, (double)splitnum / initial);
    printf("Test Phase %s sort left num : %ld\n", op_type, sortleftnum);
    printf("Test Phase %s sort right num : %ld\n", op_type, sortrightnum);
    printf("Test Phase %s sort right to left num : %ld\n", op_type, sortrighttoleftnum);
    printf("Test Phase %s add log num : %ld\n", op_type, addlognum);
    printf("Test Phase %s tree height : %d\n", op_type, hgbtree->height);

    // gettimeofday(&start_time, NULL);
    // RangeLookUp(hgbtree, min_key, max_key, method);
    // gettimeofday(&end_time, NULL);
    // time_interval_us = 1000000ULL * (end_time.tv_sec - start_time.tv_sec) + end_time.tv_usec - start_time.tv_usec;
    // printf("Test Phase Scan time : %lu ns (%.6f s)\n", time_interval_us * 1000ULL, time_interval_us / 1000000.0);
    // printf("Test Phase Scan Throughput = %.6f Mops/sec\n", initial / (time_interval_us / 1000000.0) / 1000000.0);

    printf(">>> Test Phase end........... <<<\n");

    reset_all_logs(hgbtree);
    buffer.clear();
    values.clear();
    threads.clear();

    // 遍历所有线程的记录数据，将每个线程的记录累加到 records 数组中，并统计总的插入数量 insert_nbs
    // for (int ik = 0; ik < 10; ik++) {
    //     for (int jf = 0; jf < 5000000; jf++) {
    //         if (ik == 0 && record[ik][jf] != 0) {
    //             records[jf] = record[ik][jf];
    //         }
    //         if (ik > 0) {
    //             if (record[ik][jf] != 0 && records[jf] == 0) {
    //                 records[jf] = record[ik][jf];
    //             }
    //             if (record[ik][jf] != 0 && records[jf] != 0) {
    //                 records[jf] = records[jf] + record[ik][jf];
    //             }
    //         }
    //     }
    //     insert_nbs = insert_nb[ik] + insert_nbs;
    // }

    // 尾延迟测试
    // uint64_t cnt = 0;
    // uint64_t nb_min = insert_nbs * 0.1;
    // uint64_t nb_50 = insert_nbs / 2;
    // uint64_t nb_90 = insert_nbs * 0.9;
    // uint64_t nb_99 = insert_nbs * 0.99;
    // uint64_t nb_999 = insert_nbs * 0.999;
    // uint64_t nb_9999 = insert_nbs * 0.9999;
    // bool flag_50 = false, flag_90 = false, flag_99 = false, flag_min = false, flag_999 = false, flag_9999 = false;
    // double latency_50, latency_90, latency_99, latency_min, latency_999, latency_9999;
    // for (int i = 0; i < 50000000 && !(flag_min && flag_50 && flag_90 && flag_99 && flag_999 && flag_9999); i++) {
    //     cnt += records[i];
    //     if (!flag_min && cnt >= nb_min) {
    //         latency_min = (double)i / 10.0;
    //         flag_min = true;
    //     }
    //     if (!flag_50 && cnt >= nb_50) {
    //         latency_50 = (double)i / 10.0;
    //         flag_50 = true;
    //     }
    //     if (!flag_90 && cnt >= nb_90) {
    //         latency_90 = (double)i / 10.0;
    //         flag_90 = true;
    //     }
    //     if (!flag_99 && cnt >= nb_99) {
    //         latency_99 = (double)i / 10.0;
    //         flag_99 = true;
    //     }
    //     if (!flag_999 && cnt >= nb_999) {
    //         latency_999 = (double)i / 10.0;
    //         flag_999 = true;
    //     }
    //     if (!flag_9999 && cnt >= nb_9999) {
    //         latency_9999 = (double)i / 10.0;
    //         flag_9999 = true;
    //     }
    // }

    // printf("min latency (10.00%) : %.2lf μs\n", latency_min);
    // printf("medium latency (50.00%) : %.2lf μs\n", latency_50);
    // printf("90.00%% latency : %.2lf μs\n", latency_90);
    // printf("99.00%% latency : %.2lf μs\n", latency_99);
    // printf("99.90%% latency : %.2lf μs\n", latency_999);
    // printf("99.99%% latency : %.2lf μs\n", latency_9999);

    DestroyTree(hgbtree);
    return 0;
}
