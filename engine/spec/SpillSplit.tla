---------------------------- MODULE SpillSplit ----------------------------
\* The commit protocol of the split-image spill entry (plan/0156),
\* model-checked for crash atomicity: a set is committed only by writing
\* its top-level member LAST; a crash at any step leaves files on disk
\* that a restart's adoption sweeps, never a committed partial set.
\* Variables (one entry in flight, NStages of 1, page units elided):
\*   writing      an entry is in flight and uncommitted
\*   files        the member files this process has on disk
\*   committed    the top-level member of the in-flight entry exists
\*   crashed      the latest attempt ended in a crash
\*   adoptRuns    how many adoptions have run (bounded)
EXTENDS Naturals, TLC

CONSTANTS NStages
VARIABLES writing, files, committed, crashed, adoptRuns

\* Member 0 is the top level (the commit record); 1..NStages are the stages.
Stages == 1 .. NStages
Members == 0 .. NStages
Complete == Stages \subseteq files /\ 0 \in files

Init ==
    /\ writing = FALSE
    /\ files = {}
    /\ committed = FALSE
    /\ crashed = FALSE
    /\ adoptRuns = 0

\* The writer: stages one by one, then the top-level last.
\* WriteMember("top") is the commit point, and only once the stages are out.
PutReserve ==
    /\ ~writing
    /\ writing' = TRUE
    /\ crashed' = FALSE
    /\ UNCHANGED <<files, committed, adoptRuns>>

WriteMember(f) ==
    /\ writing
    /\ f \in Members
    /\ f \notin files
    /\ f = 0 => Stages \subseteq files
    /\ files' = files \union {f}
    /\ committed' = (committed \/ (f = 0))
    /\ UNCHANGED <<writing, crashed, adoptRuns>>

\* A crash at any member of an uncommitted set: the files of this attempt
\* are orphans on disk, nothing is committed, an adoption sweeps them.
CrashAtAnyMember ==
    /\ writing
    /\ ~committed
    /\ ~Complete
    /\ writing' = FALSE
    /\ crashed' = TRUE
    /\ committed' = FALSE
    /\ UNCHANGED <<files, adoptRuns>>

\* Restart: adoption keeps the committed set as it is and sweeps the
\* orphans of an uncommitted one.  Bounded by the counter.
Adopt ==
    /\ adoptRuns < 2
    /\ ~committed
    /\ adoptRuns' = adoptRuns + 1
    /\ files' = {}
    /\ UNCHANGED <<writing, committed, crashed>>

TakeEntry ==
    /\ committed
    /\ committed' = FALSE
    /\ files' = {}
    /\ UNCHANGED <<writing, crashed, adoptRuns>>

CrashedIdle ==
    /\ crashed /\ ~writing /\ ~committed
    /\ UNCHANGED <<writing, files, committed, crashed, adoptRuns>>

Next ==
    \/ PutReserve
    \/ \E f \in Members : WriteMember(f)
    \/ CrashAtAnyMember
    \/ TakeEntry
    \/ Adopt
    \/ CrashedIdle

Spec == Init /\ [][Next]_<<writing, files, committed, crashed, adoptRuns>>
InvListedImpliesComplete == committed => Complete
InvOrphansNeverCommitted == committed => ~crashed
TypeOK ==
    /\ writing \in BOOLEAN /\ committed \in BOOLEAN /\ crashed \in BOOLEAN
    /\ files \subseteq Members /\ adoptRuns \in 0 .. 2

============================================================================
