#!/bin/bash
# Print one line per thread of <pid>: tid comm utime_ticks stime_ticks voluntary_ctxt nonvoluntary_ctxt.
# io_uring's iou-wrk/iou-sqp workers are tasks of the process, so their kernel time shows up here.
for t in /proc/"$1"/task/*; do
    read -r stat < "$t/stat" || continue
    comm=$(cat "$t/comm")
    rest=${stat##*) }
    # fields after ") ": state(3) ... utime(14) stime(15) -> indices 11, 12 of rest
    set -- $rest
    v=$(awk '/^voluntary_ctxt/{print $2}' "$t/status"); nv=$(awk '/^nonvoluntary_ctxt/{print $2}' "$t/status")
    echo "${t##*/} $comm ${12} ${13} $v $nv"
done
