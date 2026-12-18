# Sleep preparation

The Linux task freezer is an opt-in diagnostic. Run `make iso` and then
`bash tools/test/hardware/sleep_freezer.sh`. A temporary QEMU guest selects `freezer`
in `/sys/power/pm_test`, writes `mem` twice, runs a combined device cycle, checks its child can be signalled
and reaped, and verifies that `none` rejects a sleep request.

The requesting thread stays runnable. The freezer wakes interruptible Linux
sleepers and asks running threads to reschedule. They park at the existing
return-to-user barrier. The root cgroup's live and parked counters include
descendant groups. The test only succeeds when every live Linux task except
the owner is parked. After five seconds it returns `EBUSY` if a task cannot
reach the barrier, for example during a job-control stop. Both paths release
the PM request and wake the waiters. Independent cgroup freeze requests remain
in force. The power test level cannot be changed while a cycle runs.

This diagnostic leaves kernel workers, NT and Mach personalities outside the
barrier. The devices level also freezes Linux tasks before synchronizing storage. It thaws them after the driver cycle, including on an error. Before actual platform sleep,
cover all task personalities, quiesce in-flight kernel work, save CPU and
interrupt state, install the firmware wake path, and restore devices before
thawing applications. S3, Modern Standby and hibernation remain unavailable.
