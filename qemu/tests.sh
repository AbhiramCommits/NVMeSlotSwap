# Runs in the guest. VFIO selects the controller. Lines with RESULT are collected by collect.py.
fail=0
check() { if [ "$1" = "$2" ]; then echo "ok: $3"; else echo "FAILED: $3 (got $1, want $2)"; fail=1; fi; }

nvmeslotswap ident $VFIO; check $? 0 "identify and the firmware slot log"

# QEMU has no Firmware Image Download, so the driver must report that and leave the I/O alone.
nvmeslotswap swap-test --queues 1 --action 3 --warmup-ms 200 --post-ms 200 --json /fw.json $VFIO
check $? 1 "a refused firmware download is reported"
echo "RESULT firmware $(cat /fw.json)"

for seed in 12345 22222 33333; do
  for run in "io_q1 --queues 1 --action none" "io_q4 --queues 4 --action none" "reset_q4 --queues 4 --action reset"; do
    set -- $run; name=$1; shift
    nvmeslotswap swap-test "$@" --depth 32 --rw 70 --seed $seed --warmup-ms 1000 --post-ms 1000 --json /r.json $VFIO
    check $? 0 "$name, seed $seed"
    echo "RESULT $name $(cat /r.json)"
  done
done
[ $fail = 0 ] && echo "guest: passed"
