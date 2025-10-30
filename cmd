sudo modprobe libcrc32c
sudo rmmod dattobd.ko
sudo insmod src/dattobd.ko
sudo ./logger_ctl setup
sudo ./app/dbdctl setup-passthrough /dev/sdb 0
