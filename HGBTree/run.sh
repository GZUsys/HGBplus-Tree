#!/bin/bash

# 编译 HGBTree 程序
g++ -O3 -g -std=c++11 -m64 -D_REENTRANT -fno-strict-aliasing -I./atomic_ops -I./pcm/src -DINTEL -Wno-unused-value -Wno-format -o ./nvmkv main.cpp -L./pcm/lib -lpcm -lpmemobj -lpmem -lpthread 
# g++ -O3 -g -std=c++11 -m64 -D_REENTRANT -fno-strict-aliasing -I./atomic_ops -I./pcm/src -DINTEL -Wno-unused-value -Wno-format -o ./nvmkv_recovery HGBTree_recovery.cpp -L./pcm/lib -lpcm -lpmemobj -lpmem -lpthread 
# g++ -O3 -g -march=native -std=c++11 -m64 -D_REENTRANT -fno-strict-aliasing -I./atomic_ops -I./pcm/src -DINTEL -Wno-unused-value -Wno-format -o ./nvmkv main.cpp -L./pcm/lib -lpcm -lpmemobj -lpmem -lpthread 

sudo rm -f /pmem0/HGBTree/pmempool
# rm -rf ./logs/*/*
# rm -rf ./logs/thread_2/insert_test_log.txt
# rm -rf ./logs/thread_4/insert_test_log.txt
# rm -rf ./logs/thread_8/insert_test_log.txt
# rm -rf ./logs/thread_16/insert_test_log.txt
# rm -rf ./logs/thread_32/insert_test_log.txt
# rm -rf ./logs/thread_64/insert_test_log.txt
# rm -rf ./logs/thread_128/insert_test_log.txt

# rm -rf ./logs/thread_1/insert_test_log.txt
# rm -rf ./logs/thread_1/read_test_log.txt
# rm -rf ./logs/thread_1/scan_test_log.txt
# rm -rf ./logs/thread_1/delete_test_log.txt
# rm -rf ./logs/thread_1/workloada_test_log.txt
# rm -rf ./logs/thread_1/workloadb_test_log.txt
# rm -rf ./logs/thread_1/workloadc_test_log.txt
# rm -rf ./logs/thread_1/workloadd_test_log.txt

# rm -rf ./logs/thread_1/*
# rm -rf ./logs/thread_2/*
# rm -rf ./logs/thread_4/*
# rm -rf ./logs/thread_8/*
# rm -rf ./logs/thread_16/*
# rm -rf ./logs/thread_32/*
# rm -rf ./logs/thread_64/*
# rm -rf ./logs/thread_128/*

# rm -rf ./logs/node_size/*

# 线程数
# thread_num=(1 2 4 8 16 32 64 128)
# thread_num=(128 64 32 16 8 4 2 1)
thread_num=(128 64 32)
# thread_num=(16)
# 测试类型
# test_type=(insert read delete scan)
# test_type=(insert read scan)
# test_type=(scan read)
# test_type=(scan)
# test_method=(1_traversal)
# test_method=(1_traversal 1_binary)

# 节点大小测试
# node_size=(256 512 1024 2048 4096)
# node_size=(512)
# for type in "${test_type[@]}"; do
#     for num in "${thread_num[@]}"; do
#         for size in "${node_size[@]}"; do
#             for round in {1..1}; do
#                 if [ "$type" = "scan" ]; then r=true; else r=false; fi

#                 echo ">>> 第 $round 次测试开始 Testing: $type | Threads: $num | Node Size: $size" >> "./logs/node_size/${type}_${num}_${size}_test_log.txt"

#                 sudo numactl --cpunodebind=1 --membind=1 \
#                     ./nvmkv -t "$num" -p "../datafile/${type}50m.csv" -o "$type" -r "$r" -y false \
#                     >> "./logs/node_size/${type}_${num}_${size}_test_log.txt"
                    
#                 echo ">>> 第 $round 次测试结束 Testing: $type | Threads: $num | Node Size: $size" >> "./logs/node_size/${type}_${num}_${size}_test_log.txt"
                
#                 sudo rm -f /pmem0/HGBTree/pmempool
#                 sleep 5
#             done
#         done
#     done
# done

# 恢复测试
# for type in "${test_type[@]}"; do
#     for num in "${thread_num[@]}"; do
#         for round in {1..1}; do
#             if [ "$type" = "scan" ]; then r=true; else r=false; fi

#             echo ">>> 第 $round 次测试开始 Testing: $type | Threads: $num" >> "./logs/1_binary/${type}_${num}_test_log.txt"

#             sudo numactl --cpunodebind=1 --membind=1 \
#                 ./nvmkv -t "$num" -p "../datafile/${type}50m.csv" -o "$type" -r "$r" -y false \
#                 >> "./logs/1_binary/${type}_${num}_test_log.txt"
                
#             echo ">>> 第 $round 次测试结束 Testing: $type | Threads: $num" >> "./logs/1_binary/${type}_${num}_test_log.txt"
            
#             sudo rm -f /pmem0/HGBTree/pmempool
#             sleep 5
#         done
#     done
# done

# 阈值选取
# for type in "${test_type[@]}"; do
#     for num in "${thread_num[@]}"; do
#         for round in {1..1}; do
#             if [ "$type" = "scan" ]; then r=true; else r=false; fi

#             echo ">>> 第 $round 次测试开始 Testing: $type | Threads: $num" >> "./logs/1_traversal/${type}_${num}_test_log.txt"

#             sudo numactl --cpunodebind=1 --membind=1 \
#                 ./nvmkv -t "$num" -p "../datafile/${type}50m.csv" -o "$type" -r "$r" -y false \
#                 >> "./logs/1_traversal/${type}_${num}_test_log.txt"
                
#             echo ">>> 第 $round 次测试结束 Testing: $type | Threads: $num" >> "./logs/1_traversal/${type}_${num}_test_log.txt"
            
#             sudo rm -f /pmem0/HGBTree/pmempool
#             sleep 5
#         done
#     done
# done

# 微基准测试
# for type in "${test_type[@]}"; do
#     for num in "${thread_num[@]}"; do
#         for round in {1..1}; do
#             if [ "$type" = "scan" ]; then r=true; else r=false; fi

#             echo ">>> 第 $round 次测试开始 Testing: $type | Threads: $num" >> "./logs/thread_${num}/${type}_test_log.txt"

#             sudo numactl --cpunodebind=1 --membind=1 \
#                 ./nvmkv -t "$num" -p "../datafile/${type}50m.csv" -o "$type" -r "$r" -y false \
#                 >> "./logs/thread_${num}/${type}_test_log.txt"
                
#             echo ">>> 第 $round 次测试结束 Testing: $type | Threads: $num" >> "./logs/thread_${num}/${type}_test_log.txt"
            
#             sudo rm -f /pmem0/HGBTree/pmempool
#             sleep 5
#         done
#     done
# done

# ycsb 测试类型
# ycsb_type=(workloada workloadb workloadc workloadd)
ycsb_type=(workloadb)

# YCSB 测试
for type in "${ycsb_type[@]}"; do
    for num in "${thread_num[@]}"; do
        for round in {1..1}; do
            r=false; y=true
            if [ "$type" = "workloadd" ]; then
                r=true; y=false
            fi
            echo ">>> 第 $round 次 YCSB 测试开始 Testing: $type | Threads: $num" >> "./logs/thread_${num}/${type}_test_log.txt"
            sudo numactl --cpunodebind=1 --membind=1 \
                ./nvmkv -t "$num" -p "../datafile/${type}.csv" -o "$type" -r "$r" -y "$y" \
                >> "./logs/thread_${num}/${type}_test_log.txt"
            echo ">>> 第 $round 次 YCSB 测试结束 Testing: $type | Threads: $num" >> "./logs/thread_${num}/${type}_test_log.txt"
            sudo rm -f /pmem0/HGBTree/pmempool
            sleep 5
        done
    done
done

# rm -rf ./logs/pm/*
test_type=(insert)
# 测试 PM 读写开销
# for type in "${test_type[@]}"; do
#     for round in {1..1}; do
#         if [ "$type" = "scan" ]; then r=true; else r=false; fi

#         echo ">>> 第 $round 次 PM 读写测试开始 Testing: $type | Threads: 1" >> "./logs/pm/${type}_pm_test_log.txt"

#         sudo numactl --cpunodebind=1 --membind=1 \
#                 ./nvmkv -t 1 -p "../datafile/${type}50m.csv" -o "$type" -r "$r" -y false \
#                 >> "./logs/pm/${type}_pm_test_log.txt"
                
#         echo ">>> 第 $round 次 PM 读写测试结束 Testing: $type | Threads: 1" >> "./logs/pm/${type}_pm_test_log.txt"
            
#         sudo rm -f /pmem0/HGBTree/pmempool
#         sleep 5
#     done
# done

# rm -rf ./logs/tail_latency/*
# test_type=(scan)
# 测试尾延迟
# for type in "${test_type[@]}"; do
#     for round in {6..8}; do
#         if [ "$type" = "scan" ]; then r=true; else r=false; fi

#         echo ">>> 第 $round 次尾延迟测试开始 Testing: $type | Threads: 10" >> "./logs/tail_latency/${type}_test_log.txt"

#         sudo numactl --cpunodebind=1 --membind=1 \
#                 ./nvmkv -t 10 -p "../datafile/${type}50m.csv" -o "$type" -r "$r" -y false \
#                 >> "./logs/tail_latency/${type}_test_log.txt"
                
#         echo ">>> 第 $round 次尾延迟测试结束 Testing: $type | Threads: 10" >> "./logs/tail_latency/${type}_test_log.txt"
            
#         sudo rm -f /pmem0/HGBTree/pmempool
#         sleep 5
#     done
# done

# for ((i = 0; i <= 1; i++)); do
#     for thread_num in 1 2 4 8 16 32 64 128; do
#         echo "thread_num = ${thread_num}"

#         # 在 NUMA node 1 上运行基准测试
#         cd /home/HGBTree || exit 1
#         sudo numactl --cpunodebind=1 --membind=1 ./main-gu-zipfian -t "${thread_num}"

#         # 清理持久内存池文件，为下一轮测试做准备
#         cd /pmem0/HGBTree || exit 1
#         sudo rm -f pool

#         sleep 2
#     done

#     echo "-------"
# done
