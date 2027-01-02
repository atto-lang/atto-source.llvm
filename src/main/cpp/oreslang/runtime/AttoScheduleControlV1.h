#ifndef ATTO_SCHEDULE_CONTROL_V1_H
#define ATTO_SCHEDULE_CONTROL_V1_H
/* Test-only control of the actor scheduler, for `atto test --race`.
 *
 * A program linked with ATTO_SCHEDULE_CONTROL=1 runs every turn on one carrier
 * in an order that the test runner decides, on a virtual clock, and writes
 * down what each turn did. Any other program contains none of this.
 * ATTO_SCHEDULE_CONTROL=2 also writes down which elements of the arrays in
 * actor state a turn used. Generated code reaches those without a call, so its
 * loads and stores have to call the hooks of clang's
 * -fsanitize-coverage=trace-loads,trace-stores.
 *
 * What the runner can choose at each step is limited to what a real run could
 * do: which of the actors that have work goes next, or that time passes until
 * the next timer while they are all still waiting for a carrier. The time limit
 * of a cleanup is no such timer: it passes only when nothing can run. Within one
 * actor the runtime's own order is kept. Tasks of main may also be interleaved
 * at every channel operation, which the language allows.
 *
 * The runner names two files before the guest's own arguments:
 *   --schedule-plan PATH    read once, before the program starts
 *   --schedule-trace PATH   created by the runtime, written as it runs
 *                           (after a crash, zero bytes follow the last record)
 * The guest cannot see either name.
 *
 * With --schedule-serve PATH as the first arguments the process instead makes
 * many runs. PATH is a file, or shm:NAME for shared memory, with an
 * AttoScheduleBlock, through which plan, input, trace and output go. For each
 * newline that it reads it makes one run, answers with the process id, and when
 * the run has ended with "exit CODE" or "signal NUMBER". A trace that does not
 * fit ends like one with too many turns.
 *
 * Plan, one directive per line:
 *   pick STEP LANE    at this step run LANE. Lane -1 lets time pass, lane 0 is
 *                     main and its tasks, and lane -2 is lane 0 where a new
 *                     task starts before one that is ready goes on
 *   random SEED       at every other step choose at random; without this line
 *                     they follow the runtime's order
 *   turns N           give up after N turns (default 20000)
 *
 * Trace, one record per line, space separated, names last:
 *   atto-schedule 1
 *   N TYPE NAME                 actor type; then its fields and messages:
 *   n TYPE state|messages TEXT  the compiler's contract text
 *   n TYPE mailbox COUNT        how many messages wait at most
 *   n TYPE cells COUNTS...      how many FIELD numbers each state field takes:
 *                               one per column, or per part of an enum
 *   D LANE KIND LANES...        the turn that runs, then every lane that could;
 *                               the first D is step 0
 *   C NANOSECONDS               the clock, after a step that let time pass
 *   V STEP LANE                 the plan asked for a lane that could not run
 *   A ACTOR LANE FRAME TYPE SERIAL   an actor was created by FRAME
 *   G FRAME ACTOR               its start was requested
 *   B FRAME ACTOR ROLE SEQ ORD  a receive (1), start (0) or tear_down (2) began
 *   K FRAME KIND OBJECT         it is waiting; for a sleep OBJECT is the deadline
 *   H FRAME KIND OBJECT         that wait is over
 *   E FRAME HOW                 it ended: 1 well, 0 failed, 2 cut short, because
 *                               its actor restarts or the program ends
 *   T FRAME TASK                a task was started
 *   J TASK                      a task ended
 *   L KIND OBJECT               an actor is ready (0) or ended (1)
 *   S FRAME ACTOR SEQ ORD CODE  a send; CODE is 0 if it was accepted
 *   P ACTOR SEQ                 the accepted message reached the mailbox
 *   X ACTOR SEQ                 it was dropped because the sending turn failed
 *   O FRAME ACTOR               a stop request
 *   R FRAME FIELD VALUE         a state read;  W the same for a write
 *   r FRAME FIELD FIRST LAST    with 2: this turn read these elements of an
 *                               array, or for FIRST -1 its length;  w the same
 *                               for writes, and v for writes that left the same value.
 *                               They follow what else the turn did
 *   Q FRAME r|w CHANNEL         a channel item was taken or added
 *   Z ACTOR FIELD VALUE         state when the actor ended
 *   M LANE                      this lane does work that is not described here
 *   F deadlock|turns            the run was given up; K records say who waits
 * FRAME 0 is main. */
#include <stddef.h>
#include <stdint.h>
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
#ifdef __cplusplus
extern "C" {
#endif
enum { ATTO_SCHEDULE_TIME = -1, ATTO_SCHEDULE_TASK = -2 };
enum { ATTO_SCHEDULE_EXIT_DEADLOCK = 97, ATTO_SCHEDULE_EXIT_TURNS = 98 };
/* Both files, or neither. Returns 0 if a file or a directive is unusable. */
int atto_schedule_open(const char *plan, const char *trace);
enum { ATTO_SCHEDULE_OUTPUT = 1 << 20 };
typedef struct {
    /* The runner sets the first two, and the process the others. */
    uint64_t plan_bytes, in_bytes, out_bytes, err_bytes, trace_bytes, reserved[3];
    char plan[1 << 17], in[1 << 16], out[ATTO_SCHEDULE_OUTPUT], err[ATTO_SCHEDULE_OUTPUT];
    char coverage[1 << 18]; /* for the coverage hooks of the runner */
    /* The trace follows, to the end of the file. */
} AttoScheduleBlock;
/* Serves requests until its input ends, then exits. Returns in every run, with
 * the plan read and the trace open. */
void atto_schedule_serve(const char *path);
int atto_schedule_active(void);
uint64_t atto_schedule_clock_ns(void);
void atto_schedule_clock_advance(uint64_t ns);
/* Chooses among the lanes, of which preferred is the runtime's own choice. */
size_t atto_schedule_pick(const int64_t *lanes, size_t count, size_t preferred);
void atto_schedule_record(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* Ends the process with a last record that says why. */
void atto_schedule_give_up(const char *why, int code) __attribute__((noreturn));
/* A 64-bit digest, for state that is text. */
uint64_t atto_schedule_digest(const void *data, size_t bytes);
/* Called without scheduler locks when nothing can run and no timer or
 * descriptor is armed. It returns if that is not a deadlock. */
void atto_schedule_on_idle(void (*idle)(void *), void *context);
void atto_schedule_idle(void);
#ifdef __cplusplus
}
#endif
#if ATTO_SCHEDULE_CONTROL >= 2
/* CHECKED: the length of this array was loaded just before, to check the index. */
enum { ATTO_SCHEDULE_WRITE = 1, ATTO_SCHEDULE_CHECKED = 2 };
#ifdef __cplusplus
extern "C" {
#endif
/* `see` hears of every access by this thread, until it is set to NULL. */
void atto_schedule_on_access(void (*see)(void *context, const void *address, int how), void *context);
void atto_schedule_access(const void *address, int how);
#ifdef __cplusplus
}
#endif
#define ATTO_SCHEDULE_ACCESS(address, how) atto_schedule_access(address, how)
#else
#define ATTO_SCHEDULE_ACCESS(address, how) ((void)0)
#endif
#define ATTO_SCHEDULE_RECORD(...) do { if (atto_schedule_active()) atto_schedule_record(__VA_ARGS__); } while (0)
#else
#define ATTO_SCHEDULE_RECORD(...) ((void)0)
#define ATTO_SCHEDULE_ACCESS(address, how) ((void)0)
#endif
#endif
