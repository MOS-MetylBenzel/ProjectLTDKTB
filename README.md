# sbpipe — Multi-device Pipe Character Driver

Bài tập lớn cuối học phần Lập trình điều khiển thiết bị (UET-VNU, HK1 2026–2027).

## Nền tảng kiểm thử
- Ubuntu VirtualBox (x86-64)
- Kernel: 7.0.0-56-generic
- Số CPU: 4

## Biên dịch
    make

## Nạp module & chạy kiểm thử
    # Test chính thức (stress test 60s)
    ./run_tests.sh ./sbpipe.ko 60 2>&1 | tee test_final.log

    # Bản lỗi cố ý (bỏ lock) để chứng minh bộ test bắt được lỗi thật
    ./run_tests.sh ./sbpipe_buggy.ko 5 2>&1 | tee test_buggy.log

## Cấu trúc thư mục
- sbpipe.c: driver chính (2 thiết bị độc lập /dev/sbpipe0, /dev/sbpipe1, mutex + wait_queue, O_NONBLOCK, poll(), ghi nguyên tử <= 64B, stream_open())
- sbpipe_buggy.c: bản cố ý bỏ lock gây hung task & Call Trace trong dmesg
- test_sbpipe.c: bộ test C (TC01-TC11, TC13 stress test 4W/4R >= 60s)
- run_tests.sh: script chạy tự động toàn bộ test (TC12 rmmod, TC14 dmesg)
- Makefile: biên dịch module và chương trình kiểm thử
