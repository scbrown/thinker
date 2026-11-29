
#include "neural.h"
#include "na_policy.h"
#include "savegame.h"
#include "veh.h"
#include "tech.h"
#include "build.h"
#include "base.h"
#include "basewin.h"
#include "gui_dialog.h"
#include "faction.h"
#include "lib/ini.h"
#include "na_order_policy.h"

/*
The observation sink.

Deliberately NOT debug_log: `debug()` compiles to nothing outside BUILD_DEBUG
(main.h:35,46), and the A0 spike has to produce evidence from the release DLL
that people will actually run. So this writes its own file, unconditionally.

One JSON object per line, appended. JSONL because the orchestrator's decision log
is JSONL and because a partial write costs one line rather than the file.
*/
static const char* NA_LOG_PATH = "na-observations.jsonl";

static FILE* na_log = NULL;
static FILE* na_outcome_log = NULL;
static const char* na_run_id();

static FILE* na_log_open() {
    if (!na_log) {
        na_log = fopen(NA_LOG_PATH, "at");
    }
    return na_log;
}

static FILE* na_outcome_log_open() {
    if (!na_outcome_log) {
        na_outcome_log = fopen("na-outcomes.jsonl", "at");
    }
    return na_outcome_log;
}

/*
Release the sink on the way out of the process.

Only the paths that call exit() deliberately need this — na_log_record flushes
every committed line already, so nothing that reached the file can be lost by
skipping it. It exists so that the ordering is written down rather than assumed:
the next person to add a buffered destination alongside this FILE* should have a
place to close it, instead of trusting exit() to have opinions about their sink.
*/
static void na_log_close() {
    if (na_log) {
        fclose(na_log);
        na_log = NULL;
    }
    if (na_outcome_log) {
        fclose(na_outcome_log);
        na_outcome_log = NULL;
    }
}

/*
Commit one finished record to the log.

Records are built in memory rather than printed straight to the file because A1
needs the same bytes as an HTTP body, and because the last two fields (`tier`,
`applied`) are only known after the decision returns — so the line cannot be
streamed out as it is composed.

A record that failed to build is dropped rather than written. A half-built world
view is not a smaller world view: it is an unparseable line that the orchestrator
silently skips, which shows up weeks later as unexplained low coverage.
*/
/*
Escape straight into a FILE*, for the log lines that are not world views.

The autoload trace and the command channel write small fixed records and have no
reason to allocate a buffer. Routed through na_buf_escaped rather than repeating
the escape table, because two copies of that table is exactly how one of them
ends up missing a case.
*/
static void na_write_escaped(FILE* fp, const char* s) {
    NaBuf tmp;
    na_buf_init(&tmp);
    na_buf_escaped(&tmp, s);
    if (!tmp.failed && tmp.data) {
        fputs(tmp.data, fp);
    }
    na_buf_free(&tmp);
}

static void na_log_record(NaBuf* w) {
    if (w->failed || !w->data) {
        return;
    }
    FILE* fp = na_log_open();
    if (!fp) {
        return;
    }
    fputs(w->data, fp);
    fputc('\n', fp);
    // Flushed per line: a crash mid-turn is exactly when we most want the log,
    // and terranx.exe crashing is not hypothetical.
    fflush(fp);
}

static void na_outcome_record(NaBuf* w) {
    if (w->failed || !w->data) {
        return;
    }
    FILE* fp = na_outcome_log_open();
    if (!fp) {
        return;
    }
    fputs(w->data, fp);
    fputc('\n', fp);
    fflush(fp);
}

static void na_outcome_head(NaBuf* w, const char* event, int faction_id) {
    na_buf_printf(w, "{\"schema\":\"na.outcome.v1\",\"event\":\"%s\"", event);
    na_buf_printf(w, ",\"turn\":%d,\"faction_id\":%d", *CurrentTurn, faction_id);
    na_buf_printf(w, ",\"run_id\":\"%s\"", na_run_id());
}

void na_outcome_unit_action(int faction_id, int unit_id, bool naval, bool moved) {
    NaBuf w;
    na_buf_init(&w);
    na_outcome_head(&w, "unit.action", faction_id);
    na_buf_printf(&w, ",\"unit_class\":%d,\"unit_id\":%d}", unit_id, unit_id);
    na_outcome_record(&w);
    na_buf_free(&w);
    if (naval) {
        if (moved) {
            na_buf_init(&w);
            na_outcome_head(&w, "naval.movement", faction_id);
            na_buf_printf(&w, ",\"unit_class\":%d,\"unit_id\":%d}", unit_id, unit_id);
            na_outcome_record(&w);
            na_buf_free(&w);
        }
        na_buf_init(&w);
        na_outcome_head(&w, "naval.action", faction_id);
        na_buf_printf(&w, ",\"unit_class\":%d,\"unit_id\":%d}", unit_id, unit_id);
        na_outcome_record(&w);
        na_buf_free(&w);
    }
}

void na_outcome_unit_produced(int faction_id, int unit_id) {
    if (unit_id < 0 || unit_id >= MaxProtoNum || Units[unit_id].triad() != TRIAD_SEA) {
        return;
    }
    NaBuf w;
    na_buf_init(&w);
    na_outcome_head(&w, "naval.production", faction_id);
    na_buf_printf(&w, ",\"unit_class\":%d,\"unit_id\":%d}", unit_id, unit_id);
    na_outcome_record(&w);
    na_buf_free(&w);
}

void na_outcome_unit_killed(int victim_faction_id, int victim_unit_id,
    int attacker_faction_id) {
    NaBuf w;
    na_buf_init(&w);
    na_outcome_head(&w, "unit.lost", victim_faction_id);
    na_buf_printf(&w, ",\"unit_class\":%d}", victim_unit_id);
    na_outcome_record(&w);
    na_buf_free(&w);
    if (attacker_faction_id >= 0 && attacker_faction_id < MaxPlayerNum
    && attacker_faction_id != victim_faction_id) {
        na_buf_init(&w);
        na_outcome_head(&w, "unit.killed", attacker_faction_id);
        na_buf_printf(&w, ",\"unit_class\":%d}", victim_unit_id);
        na_outcome_record(&w);
        na_buf_free(&w);

        na_buf_init(&w);
        na_outcome_head(&w, "combat.resolved", attacker_faction_id);
        na_buf_puts(&w, ",\"posture\":\"attack\",\"outcome\":\"won\"}");
        na_outcome_record(&w);
        na_buf_free(&w);

        na_buf_init(&w);
        na_outcome_head(&w, "combat.resolved", victim_faction_id);
        na_buf_puts(&w, ",\"posture\":\"defense\",\"outcome\":\"lost\"}");
        na_outcome_record(&w);
        na_buf_free(&w);
    }
}

void na_outcome_base_lifecycle(int faction_id, int base_id, bool sea, bool founded) {
    NaBuf w;
    na_buf_init(&w);
    na_outcome_head(&w, founded ? "base.founded" : "base.lost", faction_id);
    na_buf_printf(&w, ",\"base_id\":%d,\"terrain\":\"%s\"}",
        base_id, sea ? "sea" : "land");
    na_outcome_record(&w);
    na_buf_free(&w);
}

/*
The contract preamble every world view starts with.

`schema_version`, `engine`, `scope`, `turn` and `faction` are the contract's five
required fields (contract.py: WorldView); `surface_id` is invariant 5, the coverage
key, and must match the frozen registry in surfaces.py.

`trace.traceparent` makes the adapter the trace root, which is the right shape:
the game is the root of the causality, and the orchestrator continues the trace
rather than starting one (docs/observability.md §4). The DLL's entire telemetry
job is this field — export stays in the orchestrator because the DLL must not
block the game's message pump on a network write.

The trace id is built from turn, faction and a per-record counter rather than from
a random source. It has to be unique within a run and reproducible from the log
line, and rand() in a game DLL shares the engine's seed — drawing from it would
perturb map generation and combat, which is a genuinely terrible way to acquire
a trace id.
*/
static unsigned na_trace_seq = 0;

/*
Fixed per process, varying between runs. Wall-clock at first use: this separates two runs of
the same save, which the turn/faction/counter triple alone cannot — replay the same save and
every trace id repeats, so two runs collate into one trace and the spans interleave.

Deliberately not drawn from the engine's RNG, which is the *game's* RNG: this is a correlation
id, not a secret, and perturbing map generation to obtain one would be a bad trade.
*/
static unsigned int na_session_salt() {
    static unsigned int salt = 0;
    if (salt == 0) {
        salt = (unsigned int)time(NULL);
    }
    return salt;
}

/*
Which run of this process is speaking (na-bzd).

The orchestrator cannot see that the game has died. Nothing on its side counts down while a
decision loop is blocked, so `decision_deadline_ms` — which fixed the case where the engine is
alive and has stopped waiting (na-t3h) — does nothing at all for the case where the engine is
GONE. Measured 2026-08-02: the game was killed mid-decision and relaunched, and the
still-running orchestrator's /agent/waiting offered four decisions at turn 40, status
"pending", ages 600-1275s, every one raised by a process that had been dead for twenty minutes.
Claiming and answering one returned the ordinary success response. An attached agent had no way
to tell them from live work, and neither did the queue.

This string is the whole signal. The orchestrator never parses it and never orders it; it asks
one question — is this the same string as last time — and when the answer is no it retires
every decision left over from the run before, so /agent/waiting stops offering them and a late
submit is refused with a message that names the dead run instead of a bare conflict.

WHY IT IS SUFFICIENT, which is the only interesting property here. It must be stable for the
life of this process and different in any two processes the orchestrator could see one after
the other. Three components, each covering exactly what the others cannot:

  - GetCurrentProcessId separates runs that OVERLAP: two live processes never share a pid.
  - GetTickCount separates runs that do NOT overlap, where the pid may have been recycled. It
    is milliseconds since boot and monotonic, so the later process reads a strictly larger
    value. Matching would take two DLL loads inside one millisecond, and the second terranx.exe
    cannot start until the first has exited.
  - time(NULL) separates runs across a REBOOT, which is the one event that resets the tick
    count.

Deliberately not drawn from any RNG, and emphatically not the engine's: rand() in a game DLL
shares the game's seed, so drawing from it perturbs map generation and combat. Acquiring a
correlation id is not worth changing the game — the same trade na_session_salt above already
refuses, for the same reason.

na_session_salt is not reused for this even though it is also fixed per process. It is one
second of wall clock and nothing else, so two runs of the same save started inside one second
share it; and it is folded into a trace word, so widening it would change every trace id the
adapter has ever emitted. A run id and a trace salt want different guarantees.

Written by na_write_head, so it rides on OBSERVATION records too — deliberately unlike
na_write_decision_deadline below, which is decide-only because a deadline asserts a wait that an
observation never performs. This asserts nothing about waiting: it names the process, which is
equally true of a record that posts nothing and waits for nobody. It also earns its place there,
because na-observations.jsonl is one file appended across every run of the game and until now
nothing in it marked where one run ended and the next began.
*/
static const char* na_run_id() {
    static char run_id[32] = {0};
    if (!run_id[0]) {
        snprintf(run_id, sizeof(run_id), "%08lx-%08lx-%04x",
            (unsigned long)time(NULL),
            GetTickCount(),  // already DWORD, i.e. unsigned long — casting it warns
            (unsigned)(GetCurrentProcessId() & 0xffff));
    }
    return run_id;
}

/*
What the engine knows about the asymmetry this decision was made under.

**fairness** stamps only the two inputs the engine actually has: which slot this faction is,
and the difficulty. The ledger itself is derived in the orchestrator (fairness.py) because
three of its entries change which side they favour as difficulty moves and two are inert under
the fork's shipped defaults — a static list hardcoded here would declare handicaps that are not
in force and mislabel ones that are. Reporting the inputs and deriving the rules in one place
is the division that keeps the ledger honest.
*/
static void na_write_fairness(NaBuf* w, int faction_id) {
    static const char* levels[] = {
        "citizen", "specialist", "talent", "librarian", "thinker", "transcend"
    };
    const int level = *DiffLevel;
    na_buf_puts(w, ",\"fairness\":{\"slot\":\"");
    na_buf_puts(w, is_human(faction_id) ? "human" : "ai");
    na_buf_puts(w, "\",\"difficulty\":\"");
    na_buf_puts(w, level >= 0 && level < 6 ? levels[level] : "unknown");
    // handicaps is deliberately EMPTY, not absent: the orchestrator derives the ledger from
    // these two inputs. An adapter that knows asymmetries the ledger does not model may stamp
    // its own entries instead, and fairness.drift checks those rather than replacing them.
    na_buf_puts(w, "\",\"handicaps\":[]}");
}

/*
The traceparent most recently written by na_write_head.

Single-threaded by construction: the engine calls these hooks on its own thread and the DLL
never spawns one, so "most recent" is unambiguous. It is read immediately by the decide paths,
which stash it per base before anything else can overwrite it.
*/
static char na_last_trace[64];

/*
Defined below, beside the other state writers. Forward-declared rather than moved up because
na_write_head is the ONE point every world view passes through, and hanging the board off it
is what makes "every decision carries the board" true by construction rather than by thirteen
call sites all remembering.
*/
static void na_write_bases(NaBuf* w, int faction_id);

static void na_write_head(NaBuf* w, const char* surface_id, const char* scope, int faction_id) {
    na_buf_printf(w, "{\"schema_version\":\"0.1\",\"engine\":\"thinker\"");
    na_buf_printf(w, ",\"scope\":\"%s\",\"surface_id\":\"%s\"", scope, surface_id);
    na_buf_printf(w, ",\"turn\":%d", *CurrentTurn);
    na_buf_printf(w, ",\"faction_id\":%d", faction_id);
    na_buf_puts(w, ",\"faction\":\"");
    if (faction_id > 0 && faction_id < MaxPlayerNum) {
        na_buf_escaped(w, MFactions[faction_id].noun_faction);
    }
    na_buf_puts(w, "\"");
    // Which run of this process raised this. One string, compared for equality and nothing
    // else — see na_run_id above for why three clock/pid components are enough.
    na_buf_printf(w, ",\"run_id\":\"%s\"", na_run_id());
    // W3C traceparent: version-traceid(16 bytes)-spanid(8 bytes)-flags, sampled.
    // The trailing constant keeps the trace id non-zero on turn 0, which the spec
    // forbids and collectors drop. The salt is folded into the turn word rather than
    // replacing that constant, so the non-zero guarantee does not come to depend on
    // what the clock happened to read.
    na_trace_seq++;
    /*
    Formatted into na_last_trace first, then written, so there is ONE definition of the
    traceparent string. The outcome report (na_post_outcome) has to name the decision it is
    about, and the traceparent is the only identifier both sides already share: the orchestrator
    stamps no id into the reply, and a decision id exists only when an agent brain is mounted.
    Regenerating the string at report time from turn/faction/seq would be a second definition of
    a format that must agree exactly, which is how two "identical" ids drift.
    */
    snprintf(na_last_trace, sizeof(na_last_trace),
        "00-%08x%08x%08x%08x-%08x%08x-01",
        (unsigned)*CurrentTurn ^ na_session_salt(), (unsigned)faction_id,
        na_trace_seq, 0x7a1c0de,
        na_trace_seq, (unsigned)(*CurrentTurn + 1));
    na_buf_printf(w, ",\"trace\":{\"traceparent\":\"%s\"}", na_last_trace);
    na_write_fairness(w, faction_id);
    if (conf.na.board_state) {
        na_write_bases(w, faction_id);
    }
}

/*
Tell the orchestrator how long this adapter will wait before it stops caring.

Not a request and not a hint: it is a statement of fact about this engine thread. After
conf.na.llm_timeout_ms the socket read gives up, the deterministic tier's answer is applied, and
the turn moves on (invariant 9). Anything that arrives afterwards reaches nobody.

Written because the orchestrator had no way to learn that number, and the cost of not knowing
it was a whole measured run (na-t3h). The orchestrator's agent brain defaults to waiting
FOREVER, so an attached agent answering minutes late completed a decision loop for a turn that
had been resolved since — and both sides logged success. 66 adapter rows that run, every one
`applied=native` with `fallback_reason="orchestrator unreachable or slow"`, against
orchestrator records claiming applied `tier=llm` decisions for the same turns. Two well-formed
logs, flatly disagreeing about who decided the game. With this field the orchestrator gives up
FIRST, degrades honestly, and refuses the late answer instead of recording it as applied.

Emitted only on the decide paths, not by na_write_head, and that is the point of it being a
separate call: an observation posts nothing and waits for nobody, so a deadline on an
observation record would assert a wait that never happened.

Called before the world view object is closed, so it lands in the posted body AND in the
record the same buffer becomes. Both matter: the body is what fixes the bug, and the record
is what makes the fix checkable — a record that does not say which deadline it ran under
cannot be joined against an orchestrator record to ask whether the answer arrived in time,
which is the only question that would have caught na-t3h the first night.

OMITTED, not zeroed, when llm_timeout_ms <= 0. That configuration means "wait indefinitely"
(na_http.cpp: the socket deadline is only armed for timeout_ms > 0), and a literal 0 on the
wire is the one value most likely to be read as "abandon immediately" — which would turn a
deliberate no-limit run into every decision instantly degrading, with nothing in either log
that looks like a misconfiguration. Absent already means "the engine did not bound this" in the
contract, which is exactly true here. The orchestrator also collapses <= 0 to absent
(contract.py decision_deadline_seconds), so both ends agree even if one is older than the other.
*/
static void na_write_decision_deadline(NaBuf* w) {
    if (conf.na.llm_timeout_ms > 0) {
        na_buf_printf(w, ",\"decision_deadline_ms\":%d", conf.na.llm_timeout_ms);
    }
}

/*
Per-base-turn call counter.

The engine asks the same base for a production choice several times in one turn:
mod_base_reset is hooked at eleven call sites (patch.cpp:859-869) and each one runs
mod_base_build followed by mod_base_change — so every call *applies* its own answer,
and the last one to run is what the base actually builds.

Measured in real play: 21 of 24 base-turns fired twice, 11 of those pairs
disagreeing on the choice. has_gov does not separate them (it was 0 on all 45
samples), so the discriminator has to be positional.

call_seq is that discriminator, and it is what A1 needs: ask the orchestrator on
call_seq == 1 and reuse the answer for the rest of the base-turn. Then the first
and last call agree by construction, one decision produces one record, and the
"exactly one decision record per decision" invariant holds without having to
decide which of several engine paths is philosophically authoritative.

Indexed by base_id and invalidated on turn change, so it costs no bookkeeping
anywhere else. Base ids are stable within a turn, which is all this needs.
*/
static int na_seq_turn[MaxBaseNum];
static int na_seq_count[MaxBaseNum];
static bool na_seq_init = false;

static int na_next_call_seq(int base_id) {
    if (!na_seq_init) {
        for (int i = 0; i < MaxBaseNum; i++) {
            na_seq_turn[i] = -1;
            na_seq_count[i] = 0;
        }
        na_seq_init = true;
    }
    if (na_seq_turn[base_id] != *CurrentTurn) {
        na_seq_turn[base_id] = *CurrentTurn;
        na_seq_count[base_id] = 0;
    }
    return ++na_seq_count[base_id];
}

/*
The action space: every build this base may legally start, with what it costs.

Engine-authoritative by construction — membership comes from can_build_unit and
can_build (base.h:68-69), never from our own idea of what is buildable. That is what
makes an illegal order impossible rather than merely unlikely, and it is why this
enumerates and filters rather than constructing a list from rules.

Cost and effect are here because a name alone is not a decidable comparison.
"Formers" versus "Scout Patrol" cannot be weighed without cost, and a brain that
cannot compare cost will systematically over-pick expensive items
(docs/decision-inputs.md 1.1). Facilities carry the engine's own effect string,
which comes from alphax.txt — so the description is the game's, not ours.

Ids are "unit:<proto>" / "facility:<id>" rather than bare integers, mirroring the
engine's own encoding (item >= 0 is a unit proto, item < 0 is facility -item) while
keeping raw engine numbers out of the contract as opaque ints.
*/

/*
Why a build option declares no `effects` — and why the honest answer is nothing.

`Action.effects` is `{metric: delta}`: an action's IMMEDIATE, KNOWN change to a
name in the orchestrator's metric vocabulary (contract.py: Action.effects). It is
the only input to a directive trade-off, so leaving it out costs something real —
which is why this used to emit one, and why what it emitted was wrong.

It emitted {"minerals_remaining": -cost}: the item's full price as a withdrawal.
minerals_remaining is a SHORTFALL — minerals still owed on the current item — so
that declared a debt being paid down by the size of a bill. StateGuard read it the
only way the words allow, as spending 33 out of an available 6, and denied every
option on every base that had banked a single mineral (na-co2, measured turn 42:
Colony Pod 27/33, one turn from done, denied). A wrong effect is not a smaller
version of a missing one; it is arithmetic the orchestrator presents as fact.

The right number is not a better guess at the cost. It is that a build order in
this engine SPENDS NOTHING WHEN GIVEN. Minerals are paid over turns out of
mineral_surplus, so choosing an item is a commitment, not a purchase, and the two
cases are:

  continuing   the item already in production — minerals_remaining does not move
               at all. cost and minerals_accumulated are both unchanged, so the
               delta is exactly zero. Nothing to declare.
  switching    minerals_remaining is retargeted to the new item, by an amount that
               depends on the engine's retool rules (Rules->retool_strictness,
               retool_penalty_prod_change, retool_exemption, is_human, and a
               comparison against production_id_last rather than the item on
               screen). The engine's own prospective helper, mod_base_lose_minerals,
               ignores the candidate item it is passed — so there is no engine
               function to ask, only its arithmetic to copy, and a copy that drifts
               is how a number gets quietly wrong.

And even computed exactly, a switch delta is not a cost. Abandoning a 220-mineral
project for a Scout Patrol would declare minerals_remaining -209 — an improvement,
because lower is better on a shortfall. There is no delta on this metric that reads
as "what this build costs", because the metric that would carry that does not exist
in the vocabulary: there is no per-base mineral pool (minerals_accumulated is base
state, not a measurement metrics.py names). That gap is the real finding, recorded
here and in docs/directives.md rather than papered over with a plausible number.

What this costs, stated so nobody discovers it by surprise: base.production actions
seed no hop-0 directive retrieval and produce no Tradeoff rows. Directives still
reach the surface through `subjects` and the survival-priority floor, and every
option still carries `cost` and both turn estimates, so the BRAIN can still weigh
price — it is the orchestrator's computed trade-off that is empty, and empty
because nothing true was available to put in it.

Contrast base.hurry below, which does declare both of its effects and means them:
hurrying spends energy_reserves now and drives minerals_remaining to zero now. That
surface is the one this field was designed for, and it is the reason the field is
not the problem here.
*/

// Emit the two turn estimates for one candidate item. surplus <= 0 means never, which is
// real: a base with no mineral surplus genuinely cannot finish anything.
static void na_write_turns(NaBuf* w, int cost, int surplus, int banked, bool is_current) {
    if (surplus <= 0) {
        na_buf_puts(w, ",\"turns_if_switched\":null");
        return;
    }
    int t_switch = (cost + surplus - 1) / surplus;
    na_buf_printf(w, ",\"turns_if_switched\":%d", t_switch);
    if (is_current) {
        int left = cost - banked;
        if (left < 0) { left = 0; }
        na_buf_printf(w, ",\"turns_if_continued\":%d", (left + surplus - 1) / surplus);
    }
}

static void na_write_action_space(NaBuf* w, int base_id) {
    int count = 0;
    const int faction_id = Bases[base_id].faction_id;

    /*
    Costs are normalised to MINERALS here.

    The engine stores item cost in "rows"; actual minerals is cost * cost_factor, which
    varies by faction and difficulty (main.h:255 lists 13,12,11,10,8,7 by level). The base
    state reports minerals_accumulated in raw minerals, so shipping raw row costs
    alongside it would mix two units in one world view - and the brain would do confident
    arithmetic on incompatible numbers. Measured before this fix: Colony Pod cost 3
    against minerals_accumulated 4, which reads as almost affordable and is actually 30
    versus 4.
    */
    const int mineral_factor = mod_cost_factor(faction_id, RSC_MINERAL, -1);

    /*
    Turns are computed here rather than left to the brain.

    The original reasoning was to ship cost and accumulated minerals and let the brain
    divide, on the grounds that a pre-computed figure would be subtly wrong for a
    partially-built item. Measurement changed the calculus: across two runs on the same
    world view, Haiku computed (33-4)/2 correctly once and then 22/2 - silently dropping the
    4 banked minerals - the next time. An arithmetic slip in the input to a strategic
    judgement is worse than a documented approximation.

    So both numbers are given explicitly, and they are DIFFERENT numbers on purpose:

      turns_if_switched   ceil(cost / surplus), ignoring accumulated minerals. Switching
                          item category in this engine forfeits progress, so ignoring the
                          bank is the conservative and usually correct reading.
      turns_if_continued  only on the item currently in production, where the bank does
                          apply: ceil((cost - accumulated) / surplus).

    Naming them separately is the point. A single "turns" field would have to pick one
    meaning and would be wrong half the time.
    */
    BASE& b = Bases[base_id];
    const int surplus = b.mineral_surplus;
    const int banked = b.minerals_accumulated;
    const int current_item = b.item();

    na_buf_puts(w, ",\"action_space\":[");

    for (int id = 0; id < MaxProtoNum; id++) {
        /*
        veh_avail, NOT can_build_unit. can_build_unit checks only proto-slot
        ownership, the colony/nutrient rule, sea adjacency and the unit cap - it never
        checks whether the prerequisite tech is known. Using it yielded 125 options for a
        turn-35 base, including Alien Artifact, which is not buildable at all.
        */
        if (!veh_avail(id, faction_id, base_id)) {
            continue;
        }
        if (!can_build_unit(base_id, id)) {
            continue;
        }
        if (count++) { na_buf_puts(w, ","); }
        na_buf_printf(w, "{\"id\":\"unit:%d\",\"action\":\"", id);
        na_buf_escaped(w, Units[id].name);
        int rows = mod_veh_cost(id, base_id, NULL);
        na_buf_printf(w, "\",\"cost\":%d,\"category\":\"unit\"", rows * mineral_factor);
        // No `effects`. Deliberate, and the reasoning is above na_write_turns.
        /*
        A one-line role, because facilities carry CFacility.effect and units carried nothing
        — so a unit's purpose had to come from the model's own recollection of a 1999 game.
        Measured: Haiku, given this action space, picked Colony Pod and justified it as
        raising THIS base's population. A Colony Pod founds a new base; the arithmetic was
        right and the mechanic was wrong, and the world view gave it nothing to check against.

        Derived from UNIT.plan, which is the engine's own classification, plus triad so a
        sea unit is not proposed as a land defender.
        */
        static const char* plan_role[] = {
            "attacks enemy units and bases", "general combat unit",
            "defends a base or position", "explores and scouts terrain",
            "intercepts enemy aircraft", "destroys a base outright",
            "controls sea zones", "carries land units across water",
            "FOUNDS A NEW BASE elsewhere - does not grow this base",
            "terraforms terrain to improve tile yields",
            "ferries minerals or nutrients to another base",
            "infiltrates and sabotages rival factions",
        };
        int plan = Units[id].plan;
        na_buf_puts(w, ",\"role\":\"");
        if (plan >= 0 && plan < (int)(sizeof(plan_role)/sizeof(plan_role[0]))) {
            na_buf_escaped(w, plan_role[plan]);
        }
        int tri = Units[id].triad();
        na_buf_printf(w, "\",\"triad\":\"%s\"",
                tri == TRIAD_SEA ? "sea" : (tri == TRIAD_AIR ? "air" : "land"));
        na_write_turns(w, rows * mineral_factor, surplus, banked, current_item == id);
        na_buf_puts(w, "}");
    }

    for (int id = 1; id <= SP_ID_Last; id++) {
        // Same reasoning: facility_avail is the engine's own availability test.
        if (!facility_avail((FacilityId)id, faction_id, base_id, 0)) {
            continue;
        }
        if (!can_build(base_id, id)) {
            continue;
        }
        if (count++) { na_buf_puts(w, ","); }
        na_buf_printf(w, "{\"id\":\"facility:%d\",\"action\":\"", id);
        na_buf_escaped(w, Facility[id].name);
        na_buf_puts(w, "\",\"effect\":\"");
        na_buf_escaped(w, Facility[id].effect);
        na_buf_printf(w, "\",\"cost\":%d,\"maint\":%d,\"category\":\"%s\"",
            Facility[id].cost * mineral_factor, Facility[id].maint,
            id >= SP_ID_First ? "project" : "facility");
        // No `effects`. Deliberate, and the reasoning is above na_write_turns.
        na_write_turns(w, Facility[id].cost * mineral_factor, surplus, banked,
                       current_item == -id);
        na_buf_puts(w, "}");
    }

    na_buf_printf(w, "],\"action_space_size\":%d,\"cost_unit\":\"minerals\"", count);
}

/*
Faction-level economy, on every surface.

A base deciding whether to spend 81 of 82 energy credits cannot judge that from the price
alone: the question is what else that energy buys and whether it comes back. Measured, this
was the whole gap on base.hurry - the surface split 6/4 across ten identical prompts until
the faction's standing plan and its economy were in front of it.

These names are the orchestrator's metric vocabulary (orchestrator/src/neural_amplifier/
metrics.py), not engine field names, because a directive may only be written against a name
the world view actually reports. Shipping them under the engine's own names would leave every
faction-scope directive permanently unmeasurable - which reads in a record as compliance
rather than as a gap.

What is excluded is *approximation*, not aggregation. A metric that is quietly wrong is worse
than one that is absent, because absent reads as "cannot be checked" and wrong reads as fact —
so nothing here is estimated. Summing a field the engine maintains per base is not an estimate,
it is arithmetic, and drone_total is exactly that: the engine keeps no faction-level count, so
the only honest way to report a name the vocabulary already contains is to add the bases up.

Emitted under the contract's `metrics` key, which is the one place the orchestrator reads
numbers by name (contract.py: WorldView.metrics). It used to be `faction_state`, which meant
the values reached the prompt but not the directive evaluator — every faction-scope directive
came back UNMEASURABLE while the numbers it wanted were sitting in the same payload.
*/
/*
Which faction is mid-accumulation, or -1.

mod_production_phase zeroes energy_surplus_total, facility_maint_total, turn_commerce_income
and labs_total, then re-accumulates them one base at a time. mod_base_build fires inside that
window, so a base.production world view built there sees a PARTIAL sum.

Measured 2026-08-02, turn 135: Hive and University reported energy_income 0 and labs_output 0
on base.production while carrying 49 and 55 bases, and the SAME factions reported 6/25 and
127/396 on faction.tech in the same turn. A 49-base faction has neither zero energy nor zero
labs; the totals had simply not been summed yet.

Single int rather than a set, because the engine processes one faction's production phase at a
time on one thread. If that ever stops being true this becomes wrong silently, which is why it
is stated here rather than left to be inferred.
*/
static int na_accumulating_faction = -1;

void na_accumulate_begin(int faction_id) {
    na_accumulating_faction = faction_id;
}

void na_accumulate_end(int faction_id) {
    if (na_accumulating_faction == faction_id) {
        na_accumulating_faction = -1;
    }
}

static void na_write_faction_metrics(NaBuf* w, int faction_id, bool pairs) {
    Faction& plr = Factions[faction_id];
    na_buf_printf(w, pairs ? " energy_reserves=%d" : "\"energy_reserves\":%d", plr.energy_credits);
    /*
    NET energy income, not gross. energy_surplus_total alone is the wrong number under this
    name, and the name is the one that matters: the orchestrator uses energy_income as the RATE
    OF CHANGE of energy_reserves (directives.py RATE_OF), dividing a one-off cost by it to
    report setback_turns. Reserves move by NET income per turn, so a gross denominator makes
    every setback figure systematically optimistic — and _setback's own docstring says a setback
    figure with a bad denominator is worse than no figure, because it looks like the one piece
    of hard arithmetic in the block.

    Three ways energy_surplus_total is not income (base.cpp / game.cpp, read 2026-08-02):
      - per-base contribution is clamp(base->energy_surplus, 0, 99999), so a base running a
        deficit contributes 0 rather than a negative. It is not even a true sum, and the value
        can never be <= 0 — so "net income is negative, this never recovers" was previously
        unrepresentable.
      - commerce is excluded.
      - facility maintenance is never subtracted.

    The expression below is the ENGINE'S OWN, from game.cpp:1851
        f->unk_17 = f->energy_surplus_total + f->turn_commerce_income - f->facility_maint_total;
    which is the engine computing true net separately — proof that the gross field was never
    meant to be read as income. Recomputed here from the three live fields rather than reading
    unk_17, because unk_17 is only refreshed at that one point in turn upkeep and metrics are
    emitted at decision time; the components are what is current when we are asked.

    This stays arithmetic, not estimation, which is what this function's contract requires.
    */
    /*
    OMITTED, not zeroed, while this faction's totals are mid-accumulation (na-an6).

    _setback's own doctrine: a figure with an invented denominator is worse than no figure,
    because it looks like the one piece of hard arithmetic in the block. A half-summed
    energy_income is exactly that — and worse than invented, because 0 is a value the
    vocabulary now genuinely admits (na-s4e made "net income is negative" representable), so a
    reader cannot tell "not summed yet" from "this faction really earns nothing".

    Absent is unambiguous: a directive against a missing metric reads UNMEASURABLE, which is
    the true state, and the orchestrator already handles it.
    */
    const bool totals_ready = (faction_id != na_accumulating_faction);
    if (totals_ready) {
        na_buf_printf(w, pairs ? " energy_income=%d" : ",\"energy_income\":%d",
                      plr.energy_surplus_total + plr.turn_commerce_income - plr.facility_maint_total);
        na_buf_printf(w, pairs ? " labs_output=%d" : ",\"labs_output\":%d", plr.labs_total);
    }
    na_buf_printf(w, pairs ? " base_count=%d" : ",\"base_count\":%d", plr.base_count);
    na_buf_printf(w, pairs ? " pop_total=%d" : ",\"pop_total\":%d", plr.pop_total);
    na_buf_printf(w, pairs ? " military_units=%d" : ",\"military_units\":%d", plr.total_combat_units);

    /*
    Drones, sweept from the bases because the engine keeps no faction-level total.

    metrics.py has carried this name since before anything reported it, which is the failure
    that vocabulary is supposed to prevent: a directive written against an unreported name is
    accepted at issue time and then reads UNMEASURABLE forever, which in a record looks like
    compliance rather than a gap. That mattered little while directives were hand-written; an
    agent can now issue one through issue_directive, so the name had to start meaning something
    or stop existing.

    Superdrones counted alongside drones, matching the vocabulary's own wording. They are
    separate citizens in separate engine fields, so this is a count of unhappy citizens rather
    than the weighted number the riot check uses (drone_riots compares drone_total against
    talent_total per base) — worth knowing when reading a directive written against it.
    */
    int drones = 0;
    for (int i = 0; i < *BaseCount && i < MaxBaseNum; i++) {
        if (Bases[i].faction_id == faction_id) {
            drones += Bases[i].drone_total + Bases[i].superdrone_total;
        }
    }
    na_buf_printf(w, pairs ? " drone_total=%d" : ",\"drone_total\":%d", drones);
    /*
    Our units standing on somebody else's tiles — the metric that makes a diplomatic promise
    CHECKABLE (na-nmg).

    The motivating case is real and was played: Miriam asks the Peacekeepers to withdraw from
    her territory, and "Withdraw troops to nearest base" is a promise about LATER TURNS. A
    directive is the type that carries such a commitment past the dialog, and Directive.metric
    must name something in metrics.py or it is refused at issue time — so with no name for
    "units in foreign territory" the one directive that decision most obviously needs could not
    be written at all. The answer was accepted, the troops stayed, and nothing noticed.

    Same sweep shape as the drone count above, over Vehs instead of Bases.

    whose_territory rather than sq->owner directly, and the difference is the fog. It returns
    -1 for an owner this faction has no commlink with (map.cpp:1455-1461), so a unit sitting on
    the land of a faction we have never met does not count. That is the correct reading twice
    over: we cannot have promised anything to a faction we have not met, and counting it would
    leak the existence of that faction into a number the brain reads.

    Own units only, and position only. A unit's ORDERS are not consulted — one already walking
    home still counts until it is out, which is what makes the metric fall as the promise is
    kept rather than the moment it is made.
    */
    int trespassing = 0;
    for (int i = 0; i < *VehCount; i++) {
        VEH* veh = &Vehs[i];
        if (veh->faction_id != faction_id) {
            continue;
        }
        int owner = whose_territory(faction_id, veh->x, veh->y, 0, 0);
        if (owner >= 0 && owner != faction_id) {
            trespassing++;
        }
    }
    na_buf_printf(w, pairs ? " units_in_foreign_territory=%d" : ",\"units_in_foreign_territory\":%d", trespassing);
    /*
    How many factions we are at war with (na-tit) — the metric behind the design's most-cited
    review trigger.

    na-7bk's conditional queued answers and unit-intent triggers must name something in
    metrics.py, and metrics.py only admits names an adapter emits. `at_war` was the first
    example in the design comment and the first thing refused: a standing answer that should
    stop when war breaks out could not say so, so it went on standing.

    A COUNT, not a flag, and the count is what makes it usable. The comparators are numeric, so
    a boolean would only support "is at war" — while what the design actually asks for is
    "re-raise when the war state CHANGES", and a second front is a change a boolean cannot see.
    Zero reads as peace without needing a special case.

    Commlink-gated, the same fog rule `units_in_foreign_territory` follows through
    whose_territory. A faction we have never met must not appear in a number the brain reads,
    even as an increment — that is the existence of a faction leaking through a count. In
    practice vendetta implies contact, so this is expected to change nothing; it is here because
    "expected to" is not a reason to leave a fog gate out of a fog-relevant sweep.

    `better` is left None in the vocabulary on purpose: fewer fronts is safer, more is sometimes
    the plan, and the trigger this exists for is about the number MOVING rather than about which
    way is good.
    */
    int wars = 0;
    for (int i = 0; i < MaxPlayerNum; i++) {
        if (i != faction_id && at_war(faction_id, i)
        && has_treaty(faction_id, i, DIPLO_COMMLINK)) {
            wars++;
        }
    }
    na_buf_printf(w, pairs ? " factions_at_war=%d" : ",\"factions_at_war\":%d", wars);
}

static void na_write_metrics(NaBuf* w, int faction_id, int base_id) {
    na_buf_puts(w, ",\"metrics\":{");
    na_write_faction_metrics(w, faction_id, false);
    /*
    Base-scope metrics on base-scope surfaces only.

    A faction-scope decision has no single base to report these for, and emitting
    one base's numbers on a faction decision would be worse than omitting them:
    a directive would evaluate against an arbitrary base and read as satisfied.
    metrics.py marks the scope of every name for exactly this reason.
    */
    if (base_id >= 0 && base_id < *BaseCount && base_id < MaxBaseNum) {
        BASE& b = Bases[base_id];
        const int total = mineral_cost(base_id, b.item());
        const int left = total - b.minerals_accumulated;
        const int remaining = left > 0 ? left : 0;
        na_buf_printf(w, ",\"mineral_surplus\":%d", b.mineral_surplus);
        na_buf_printf(w, ",\"minerals_remaining\":%d", remaining);
        na_buf_printf(w, ",\"pop_size\":%d", (int)b.pop_size);
        // Omitted rather than guessed when the base cannot finish anything: a
        // zero here would read as "completes this turn", which is the opposite
        // of the truth (metrics.py: absent must never read as satisfied).
        if (b.mineral_surplus > 0) {
            na_buf_printf(w, ",\"turns_to_completion\":%d",
                (remaining + b.mineral_surplus - 1) / b.mineral_surplus);
        }
    }
    na_buf_puts(w, "}");
}


/*
The base's own state — category 1 of the input checklist.

Ships accumulated minerals and surplus separately rather than a pre-computed
"turns remaining". A partially built item makes that arithmetic subtly wrong, and a
number that is quietly wrong is worse than two numbers the brain can divide.
*/
static void na_write_base_state(NaBuf* w, int base_id) {
    BASE& b = Bases[base_id];
    Faction& f = Factions[b.faction_id];
    const int support_free = unit_support_free(f.SE_support, b.pop_size);
    const int support_unit_cost = unit_support_cost(f.SE_support);
    int support_cost = 0;
    for (int i = 0; i < *VehCount; i++) {
        const VEH& veh = Vehs[i];
        if (veh.faction_id == b.faction_id && veh.home_base_id == base_id
        && (veh.state & VSTATE_REQUIRES_SUPPORT)) {
            support_cost += support_unit_cost;
        }
    }
    na_buf_puts(w, ",\"base_state\":{");
    na_buf_printf(w, "\"pop_size\":%d", (int)b.pop_size);
    na_buf_printf(w, ",\"minerals_accumulated\":%d", b.minerals_accumulated);
    na_buf_printf(w, ",\"mineral_surplus\":%d", b.mineral_surplus);
    na_buf_printf(w, ",\"nutrient_intake\":%d", b.nutrient_intake);
    na_buf_printf(w, ",\"mineral_intake\":%d", b.mineral_intake);
    // mineral_consumption also includes minerals convoyed to another base, so it
    // cannot stand in for support. The engine marks each charged unit during
    // mod_base_support; summing those marks reports the same mechanism without
    // mutating base state or guessing from intake minus surplus.
    na_buf_printf(w, ",\"support_cost\":%d", support_cost);
    na_buf_printf(w, ",\"support_free\":%d", support_free);
    na_buf_printf(w, ",\"se_support\":%d", f.SE_support);
    na_buf_printf(w, ",\"energy_intake\":%d", b.energy_intake);
    na_buf_printf(w, ",\"eco_damage\":%d", b.eco_damage);
    na_buf_printf(w, ",\"worked_tiles\":%d", b.worked_tiles);
    na_buf_printf(w, ",\"specialists\":%d", b.specialist_total);
    na_buf_printf(w, ",\"queue_size\":%d", b.queue_size);
    na_buf_printf(w, ",\"current_item\":%d", b.item());
    na_buf_puts(w, ",\"current_item_name\":\"");
    na_buf_escaped(w, prod_name(b.item()));
    na_buf_puts(w, "\"}");
}

/*
Every base this faction owns — the board the orchestrator's policy guard evaluates over.

Off unless na_board_state is set. The array rides on EVERY decision and the world view is
the prompt, so a faction with thirty bases pays for thirty bases on a decision about one of
them. That is a real cost and it buys a real thing, so it is a choice rather than a default.

OWN BASES ONLY. Another faction's would be an information cheat of the same kind
foreign_treaty_popup was (headless-harness.md 4.2), and a quieter one: the diplomacy feed at
least has a fog gate watching it, and nothing downstream would flag this.

THE ENGINE'S OWN NUMBERS, NEVER A DERIVED BOOLEAN. The temptation here is to emit
"is_border_base":true, and it is the wrong shape twice over. A threshold compiled into this
DLL is one nobody can change without a cross-compiler, and it would answer a question the
adapter has no business answering -- the adapter reports what the engine holds, and the
judgement belongs to whoever wrote the policy. So defend_range goes out as the integer it is
and a policy says `| ?d < 12` if that is what it means by "border".

defend_range is NOT a distance in tiles, and reading it as one would make every policy
written against it wrong. plan.cpp:611 computes it per faction turn as

    min over enemy bases of (map_range * region_factor * war_factor) / 2

with region_factor 2 same-region / 3 otherwise, and war_factor 1 at war / 4 at peace, capped
at MaxEnemyRange (50). So it is a WEIGHTED exposure figure where lower means more exposed,
and the same base scores 6 against an at-war neighbour and 24 against the same neighbour at
peace. Thinker's own build code treats < 12 as "wants perimeter defence" (build.cpp:200),
which is the nearest thing to a house definition of a border base.

It also REFRESHES ONCE PER FACTION TURN, in plans_upkeep, while these are emitted at decision
time. Within a turn it can therefore be stale by a few unit moves. Said plainly here because
the alternative -- recomputing it -- would be this file inventing a second definition of
exposure that drifts from the one the engine's own build decisions use.
*/
static void na_write_bases(NaBuf* w, int faction_id) {
    na_buf_puts(w, ",\"bases\":[");
    int count = 0;
    for (int i = 0; i < *BaseCount && i < MaxBaseNum; i++) {
        BASE& b = Bases[i];
        if (b.faction_id != faction_id) {
            continue;
        }
        if (count++) { na_buf_puts(w, ","); }
        na_buf_printf(w, "{\"id\":\"base:%d\"", i);
        na_buf_puts(w, ",\"name\":\"");
        na_buf_escaped(w, b.name);
        na_buf_printf(w, "\",\"pop_size\":%d", (int)b.pop_size);
        /*
        garrison_count counts units standing on the tile that are garrison-capable, at their
        target, and not sentried aboard a transport (path.cpp:488). It is the engine's own
        answer to "is anybody actually holding this base", which is the question a garrison
        policy asks -- deliberately not defender_count, which weights by unit quality and
        divides, and so cannot distinguish one defender from none.
        */
        na_buf_printf(w, ",\"garrison_count\":%d", garrison_count(b.x, b.y));
        na_buf_printf(w, ",\"defend_range\":%d", (int)b.defend_range);
        na_buf_printf(w, ",\"defend_goal\":%d", (int)b.defend_goal);
        na_buf_printf(w, ",\"mineral_surplus\":%d", b.mineral_surplus);
        na_buf_printf(w, ",\"energy_surplus\":%d", b.energy_surplus);
        na_buf_printf(w, ",\"drone_total\":%d", (int)b.drone_total);
        na_buf_printf(w, ",\"talent_total\":%d", (int)b.talent_total);
        na_buf_printf(w, ",\"current_item\":%d", b.item());
        na_buf_puts(w, ",\"current_item_name\":\"");
        na_buf_escaped(w, prod_name(b.item()));
        na_buf_puts(w, "\"}");
    }
    na_buf_puts(w, "]");
}

/*
What this base has recently been told to build, and who decided it.

Production is re-evaluated from scratch every turn. Nothing in the world view said what the
base was building last turn or why, so a brain reasoning only from the current snapshot will
flip between two defensible options turn after turn and accumulate nothing — each individual
choice arguable, the sequence useless. Half-built Recycling Tanks abandoned for a Scout Patrol
abandoned for Recycling Tanks is a decision process working exactly as designed and playing
badly.

An agent has a session and could in principle remember. It must not be asked to. Sessions
compact, reconnect, and get swapped for a different harness entirely, and the whole discipline
elsewhere in this adapter is that the payload wins over anything the brain believes it recalls.
History belongs in the world view for the same reason the board does.

`tier` on each entry is what lets the brain tell its own past reasoning from Thinker's — a
run that mixes both is otherwise a sequence of choices with no attribution, and "why did I
pick that" has no answer.

A ring buffer per base, eight deep: enough to show a pattern, small enough that 512 bases cost
about 25 KB and no allocation. Oldest is overwritten, which is the right end to lose.
*/
static const int NA_HISTORY = 8;

struct NaBuilt {
    int turn;
    int item;
    // 'l' llm, 'd' deterministic, anything else unattributed — one byte beats a pointer per
    // entry. No 'p' probe value: the observe probe reads history and never writes it, and the
    // contract has no "probe" tier to receive one.
    char tier;
};

static NaBuilt na_built[MaxBaseNum][NA_HISTORY];
static int na_built_next[MaxBaseNum];
static bool na_built_init = false;

static void na_history_reset() {
    for (int b = 0; b < MaxBaseNum; b++) {
        na_built_next[b] = 0;
        for (int i = 0; i < NA_HISTORY; i++) {
            na_built[b][i].turn = -1;
            na_built[b][i].item = 0;
            na_built[b][i].tier = '?';
        }
    }
    na_built_init = true;
}

/*
Record one base-turn's applied choice.

Called once per base-turn, from the same place the per-turn cache is written, so the engine's
several calls per base cannot inflate the history into a row of duplicates.

Loading a savegame is the case that needs guarding: base ids are reused, so a fresh game would
inherit the previous one's history and show the brain a past that never happened for these
bases. A recorded turn at or beyond the current one can only mean the clock went backwards, so
the whole buffer is dropped rather than partially trusted.
*/
static void na_history_put(int base_id, int item, char tier) {
    if (!na_built_init) {
        na_history_reset();
    }
    if (base_id < 0 || base_id >= MaxBaseNum) {
        return;
    }
    for (int i = 0; i < NA_HISTORY; i++) {
        if (na_built[base_id][i].turn >= *CurrentTurn) {
            na_history_reset();
            break;
        }
    }
    int slot = na_built_next[base_id];
    na_built[base_id][slot].turn = *CurrentTurn;
    na_built[base_id][slot].item = item;
    na_built[base_id][slot].tier = tier;
    na_built_next[base_id] = (slot + 1) % NA_HISTORY;
}

/*
The contract's `history` (WorldView.history / PriorChoice), OLDEST FIRST.

This block used to be emitted as `recent_builds`, newest first, on the reasoning that a brain
reading top-down should meet the most relevant entry first. Both halves of that were wrong in
the same way, and it cost the whole feature rather than merely some of it:

  - The orchestrator declares `history` and the system prompt explains `history`. Nothing ever
    mapped `recent_builds` onto it, so `WorldView.history` was None on every real decision and
    the prompt's continuity guidance gated on a field that was never present. The measured
    three-arm result behind that guidance (docs/decision-inputs.md §2) was obtained by setting
    `history` directly on a synthetic world view, so none of it reached a live game.
  - The payload still arrived, because WorldView allows extras and the whole object is dumped
    into the prompt. So the model was reading an unexplained block newest-first while holding a
    documented mental model that said oldest-first — which is worse than not sending it. A model
    applying the documented reading to the undocumented field takes the OLDEST entry for the most
    recent choice, and that is the na-eaa failure exactly: state handed over correctly and misread.

`item` is the action-space id ("unit:0" / "facility:4"), not the raw engine int it used to be.
The contract types it as a string, and the point of the field is that the brain can match a past
choice against an option in front of it exactly rather than by comparing display names.

The display name still rides along as `action`, matching what the action space calls it.
*/
static void na_write_history(NaBuf* w, int base_id) {
    if (!na_built_init) {
        na_history_reset();
    }
    na_buf_puts(w, ",\"history\":[");
    int written = 0;
    // Oldest first: walk the ring from the far end back to the newest entry.
    for (int back = NA_HISTORY; back >= 1; back--) {
        int slot = (na_built_next[base_id] - back + NA_HISTORY * 2) % NA_HISTORY;
        const NaBuilt& e = na_built[base_id][slot];
        if (e.turn < 0) {
            continue;
        }
        /*
        History is the PAST. mod_base_build fires several times per base-turn, and the first
        call records this turn's choice before the later ones serialise their own world view —
        so without this guard call_seq >= 2 emits a history containing the answer to the
        question it is asking. Measured: Zoloto-Gold turn 36 seq 2 carried a turn-36 entry.

        The decision path never saw it, because seq >= 2 is served from the per-turn cache and
        never reaches the brain. The emitted record is the problem: decision_stability.py takes
        the LAST row for a surface and re-decides it, which would hand the brain its own prior
        answer as history and report the resulting agreement as stability.
        */
        if (e.turn >= *CurrentTurn) {
            continue;
        }
        if (written++) {
            na_buf_puts(w, ",");
        }
        na_buf_printf(w, "{\"turn\":%d,\"item\":\"%s:%d\",\"action\":\"", e.turn,
            e.item >= 0 ? "unit" : "facility", e.item >= 0 ? e.item : -e.item);
        na_buf_escaped(w, prod_name(e.item));
        /*
        PriorChoice.tier is llm | deterministic | null, and null means "this adapter does not
        track authorship" — so anything we cannot attribute is emitted as null rather than
        flattened into "deterministic". The old code emitted "probe" here, which no call site
        ever writes and which the contract would have rejected outright, failing the whole
        world view rather than one field.
        */
        if (e.tier == 'l' || e.tier == 'd') {
            na_buf_printf(w, "\",\"tier\":\"%s\"}", e.tier == 'l' ? "llm" : "deterministic");
        } else {
            na_buf_puts(w, "\",\"tier\":null}");
        }
    }
    na_buf_puts(w, "]");
}

/*
The engine's own pick, as two fields. Factored out so the DECIDE path can append the
same bytes to its record after the call returns, rather than restating the escaping.
*/
static void na_write_native_choice(NaBuf* w, int native_choice) {
    na_buf_printf(w, ",\"native_choice\":%d", native_choice);
    na_buf_puts(w, ",\"native_choice_name\":\"");
    na_buf_escaped(w, prod_name(native_choice));
    na_buf_puts(w, "\"");
}

/*
Build the contract world view for one base's production decision.

`reveal_native` decides whether the engine's own pick goes in. It is FALSE on the decide
path and true everywhere else, because this buffer IS the request body there — see the
comment at the send site. The record still gets the fields; they are appended afterwards.

A BOOL rather than base.hurry's sentinel, and the difference is not stylistic (na-glk).
base.hurry's `native_hurried` is a tri-state whose values are 1/0, so a negative is free
to mean "not asked". A production item id has no such spare value: `prod_name` asserts
`item_id >= -SP_ID_Last && item_id < MaxProtoNum`, and NEGATIVE ids are ordinary
facilities — the captured turn-135 record carries `native_choice: -4` for Recycling
Tanks. Suppressing on `native_choice < 0` here would have silently stripped the field
from every facility decision in the RECORD too, which is the half we must keep.
*/
static void na_build_base_production(NaBuf* w, int base_id, int native_choice,
                                     int has_gov, int call_seq, bool reveal_native) {
    BASE& base = Bases[base_id];
    int faction_id = base.faction_id;

    na_write_head(w, "base.production", "base", faction_id);
    na_buf_printf(w, ",\"base_id\":%d", base_id);
    na_buf_puts(w, ",\"base\":\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"");
    na_buf_printf(w, ",\"x\":%d,\"y\":%d", base.x, base.y);

    // has_gov is mod_base_build's own second parameter. Kept because it is free and
    // documents the call's context, but it does NOT discriminate between repeated
    // calls — measured 0 on every sample. call_seq is what does.
    na_buf_printf(w, ",\"has_gov\":%d", has_gov);
    na_buf_printf(w, ",\"call_seq\":%d", call_seq);

    /*
    The engine's own pick, always RECORDED — but never sent to the brain.

    It is not merely a record: it is the fallback this decision degrades to
    (invariant 9), so the log line shows both what the deterministic tier would
    have done and what actually ran. Losing that comparison is how an A/B against
    the deterministic tier (na-6db) stops being possible.

    Which is exactly why it must not ride along in the REQUEST. na-6db's headline
    is agreement between the tiers, and agreement with an answer you were shown is
    not evidence of independent judgement — the confound points the same way as the
    hoped-for result. It also cheapens invariant-1 reasoning: "the model picked the
    legal thing" is less impressive when the legal thing was named in the prompt.
    */
    if (reveal_native) {
        na_write_native_choice(w, native_choice);
    }
    na_write_base_state(w, base_id);
    na_write_metrics(w, faction_id, base_id);
    na_write_history(w, base_id);
    na_write_action_space(w, base_id);
}

/*
base.governor_config — the build priorities in force for one player-owned base.

Strictly an observation: it reports the weights governor_priorities resolved and
never changes them. The decision itself lives in na_governor_policy (plan.cpp),
where it belongs — this file serializes, it does not decide.

Deduplicated to one line per base per turn because governor_priorities has two
call sites (build.cpp:121 and :933) and fires on every production re-evaluation.
Without the guard the same unchanged configuration would emit several times a
turn, and the orchestrator's "one record per decision" invariant cannot tell a
fresh decision from a re-read. Solved here by turn-stamping rather than by a
discriminator field, because unlike production this surface genuinely decides at
most once per turn.

`source` is the field worth reading: "player" means the human set priorities and
the deterministic tier stood aside, "deterministic" means the tier supplied them,
and "unset" means the tier is off and the base is running the flat all-ones
weighting that motivated the surface in the first place.

The opt-in gate and the dedup both live here rather than at the call site because
the in-game hook and the probe have to disagree about exactly these two rules —
the probe must emit on demand and in a stock build — and splitting them across
two files is how they drift apart.
*/
static int na_gov_seen_turn[MaxBaseNum];
static int na_gov_seen_init = 0;
static int na_gov_probing = 0;

void na_observe_base_governor_config(int base_id, int applied, int growth,
                                     int tech, int wealth, int power, int fight) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    BASE& b = Bases[base_id];
    if (!na_gov_probing) {
        // Opt-in only: an unconfigured build writes nothing at all.
        if (!conf.na.governor_policy && !llm_enabled(b.faction_id)) {
            return;
        }
        if (!na_gov_seen_init) {
            for (int i = 0; i < MaxBaseNum; i++) {
                na_gov_seen_turn[i] = -1;
            }
            na_gov_seen_init = 1;
        }
        if (na_gov_seen_turn[base_id] == *CurrentTurn) {
            return;
        }
        na_gov_seen_turn[base_id] = *CurrentTurn;
    }
    uint32_t gov = (uint32_t)b.governor_flags;

    NaBuf w;
    na_buf_init(&w);
    na_write_head(&w, "base.governor_config", "base", b.faction_id);
    na_buf_printf(&w, ",\"base_id\":%d", base_id);
    na_buf_puts(&w, ",\"base\":\"");
    na_buf_escaped(&w, b.name);
    na_buf_puts(&w, "\"");

    na_write_base_state(&w, base_id);
    na_write_metrics(&w, b.faction_id, base_id);

    // The raw bits, so a reader can confirm the policy fired for the stated reason.
    na_buf_printf(&w, ",\"governor_flags\":%u", gov);
    na_buf_printf(&w, ",\"governor_active\":%d", (gov & GOV_ACTIVE) ? 1 : 0);
    na_buf_puts(&w, ",\"priorities\":{");
    na_buf_printf(&w, "\"explore\":%d", (gov & GOV_PRIORITY_EXPLORE) ? 1 : 0);
    na_buf_printf(&w, ",\"discover\":%d", (gov & GOV_PRIORITY_DISCOVER) ? 1 : 0);
    na_buf_printf(&w, ",\"build\":%d", (gov & GOV_PRIORITY_BUILD) ? 1 : 0);
    na_buf_printf(&w, ",\"conquer\":%d", (gov & GOV_PRIORITY_CONQUER) ? 1 : 0);
    na_buf_puts(&w, "}");
    na_buf_printf(&w, ",\"defend_goal\":%d", (int)b.defend_goal);

    // The resolved weights are the actual outcome of this surface.
    na_buf_puts(&w, ",\"weights\":{");
    na_buf_printf(&w, "\"growth\":%d", growth);
    na_buf_printf(&w, ",\"tech\":%d", tech);
    na_buf_printf(&w, ",\"wealth\":%d", wealth);
    na_buf_printf(&w, ",\"power\":%d", power);
    na_buf_printf(&w, ",\"fight\":%d", fight);
    na_buf_puts(&w, "}");

    na_buf_puts(&w, ",\"tier\":\"deterministic\",\"source\":\"");
    na_buf_puts(&w, applied == 1 ? "deterministic" : (applied == 2 ? "player" : "unset"));
    na_buf_puts(&w, "\",\"applied\":\"native\"}");
    na_log_record(&w);
    na_buf_free(&w);
}

/*
base.abandon — the size-1 base whose colony pod would destroy it.

No dedup guard here, unlike base.governor_config: this fires only when a paid-for
pod is sitting in a size-1 base, which is rare, and the answer is acted on
immediately. Turn-stamping a decision that CHANGES the base would suppress the
record of a second, genuinely different decision after a reset.

Carries the growth numbers the verdict turns on — nutrient surplus and box, pop
size, whether this is the HQ, whether expansion is allowed — because "abandon: no"
is only checkable against the reason it was no.
*/
static int na_abandon_probing = 0;

void na_observe_base_abandon(int base_id, int abandon, int item_id) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    BASE& b = Bases[base_id];
    if (!na_abandon_probing && !conf.na.abandon_policy && !llm_enabled(b.faction_id)) {
        return;
    }
    NaBuf w;
    na_buf_init(&w);
    na_write_head(&w, "base.abandon", "base", b.faction_id);
    na_buf_printf(&w, ",\"base_id\":%d", base_id);
    na_buf_puts(&w, ",\"base\":\"");
    na_buf_escaped(&w, b.name);
    na_buf_puts(&w, "\"");

    na_write_base_state(&w, base_id);
    na_write_metrics(&w, b.faction_id, base_id);

    na_buf_printf(&w, ",\"item_id\":%d", item_id);
    na_buf_puts(&w, ",\"item_name\":\"");
    na_buf_escaped(&w, prod_name(item_id));
    na_buf_puts(&w, "\"");

    // The inputs the verdict actually turns on.
    na_buf_puts(&w, ",\"inputs\":{");
    na_buf_printf(&w, "\"pop_size\":%d", (int)b.pop_size);
    na_buf_printf(&w, ",\"nutrient_surplus\":%d", b.nutrient_surplus);
    na_buf_printf(&w, ",\"nutrients_accumulated\":%d", b.nutrients_accumulated);
    na_buf_printf(&w, ",\"is_headquarters\":%d",
        has_fac_built(FAC_HEADQUARTERS, base_id) ? 1 : 0);
    na_buf_printf(&w, ",\"allow_expand\":%d", allow_expand(b.faction_id) ? 1 : 0);
    na_buf_puts(&w, "}");

    na_buf_printf(&w, ",\"abandon\":%d", abandon ? 1 : 0);
    /*
    outcome reports what was DONE, which is not the same as what was decided. The
    probe takes no action at all, so it must not claim the reset or the spend — a
    record that says kept_and_reselected when nothing was reselected is exactly the
    kind of line that gets believed later.
    */
    na_buf_puts(&w, ",\"outcome\":\"");
    if (na_abandon_probing) {
        na_buf_puts(&w, "none_probe");
    } else {
        na_buf_puts(&w, abandon ? "base_spent" : "kept_and_reselected");
    }
    na_buf_puts(&w, "\",\"tier\":\"deterministic\",\"applied\":\"");
    na_buf_puts(&w, na_abandon_probing ? "none" : "native");
    na_buf_puts(&w, "\"}");
    na_log_record(&w);
    na_buf_free(&w);
}

/*
base.hq_escape — the headquarters is being captured; move it or lose it.

Fires at most once per base loss, so no dedup guard. The 1000-credit cost is a
constant in the engine and is emitted as one, so a reader does not have to know it.

Records the reserve and base_count even though the answer is currently
unconditional: they are the inputs any future LLM tier would argue from, and a
baseline with no inputs recorded cannot be A/B'd against one that has them.
*/
static int na_hq_probing = 0;

void na_observe_base_hq_escape(int base_id, int dest_base_id, int relocate) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    BASE& b = Bases[base_id];
    if (!na_hq_probing && !conf.na.hq_escape_policy && !llm_enabled(b.faction_id)) {
        return;
    }
    Faction& plr = Factions[b.faction_id];

    NaBuf w;
    na_buf_init(&w);
    na_write_head(&w, "base.hq_escape", "base", b.faction_id);
    na_buf_printf(&w, ",\"base_id\":%d", base_id);
    na_buf_puts(&w, ",\"base\":\"");
    na_buf_escaped(&w, b.name);
    na_buf_puts(&w, "\"");

    na_write_base_state(&w, base_id);
    na_write_metrics(&w, b.faction_id, base_id);

    na_buf_printf(&w, ",\"dest_base_id\":%d", dest_base_id);
    na_buf_puts(&w, ",\"dest_base\":\"");
    if (dest_base_id >= 0 && dest_base_id < *BaseCount) {
        na_buf_escaped(&w, Bases[dest_base_id].name);
    }
    na_buf_puts(&w, "\"");

    na_buf_puts(&w, ",\"inputs\":{");
    na_buf_printf(&w, "\"cost\":%d", 1000);
    na_buf_printf(&w, ",\"energy_reserves\":%d", plr.energy_credits);
    na_buf_printf(&w, ",\"base_count\":%d", plr.base_count);
    na_buf_puts(&w, "}");

    na_buf_printf(&w, ",\"relocate\":%d", relocate ? 1 : 0);
    // The probe captures nothing and pays nothing, so it must not claim otherwise.
    na_buf_puts(&w, ",\"tier\":\"deterministic\",\"applied\":\"");
    na_buf_puts(&w, na_hq_probing ? "none" : "native");
    na_buf_puts(&w, "\"}");
    na_log_record(&w);
    na_buf_free(&w);
}

void na_observe_unit_odp_attack(
int faction_id, int faction_id_tgt, int target_id, int base_id, int applied) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    Faction& plr = Factions[faction_id];
    NaBuf w;
    na_buf_init(&w);
    na_write_head(&w, "unit.odp_attack", "unit", faction_id);
    na_write_metrics(&w, faction_id, -1);
    na_buf_puts(&w, ",\"inputs\":{");
    na_buf_printf(&w, "\"odp_total\":%d", plr.satellites_ODP);
    na_buf_printf(&w, ",\"odp_available\":%d",
        max(0, plr.satellites_ODP - plr.ODP_deployed));
    na_buf_printf(&w, ",\"attack_chance\":%d", OrbitalAttackChance);
    na_buf_puts(&w, "}");
    na_buf_puts(&w, ",\"native_choice\":{");
    na_buf_printf(&w, "\"target_faction_id\":%d", faction_id_tgt);
    na_buf_printf(&w, ",\"target_id\":%d", target_id);
    na_buf_printf(&w, ",\"base_id\":%d", base_id);
    if (faction_id_tgt > 0 && faction_id_tgt < MaxPlayerNum) {
        Faction& tgt = Factions[faction_id_tgt];
        na_buf_printf(&w, ",\"target_nutrient\":%d", tgt.satellites_nutrient);
        na_buf_printf(&w, ",\"target_mineral\":%d", tgt.satellites_mineral);
        na_buf_printf(&w, ",\"target_energy\":%d", tgt.satellites_energy);
        na_buf_printf(&w, ",\"target_odp\":%d", tgt.satellites_ODP);
    }
    na_buf_puts(&w, "}");
    na_buf_puts(&w, ",\"tier\":\"deterministic\",\"applied\":\"");
    na_buf_puts(&w, applied ? "native" : "none");
    na_buf_puts(&w, "\"}");
    na_log_record(&w);
    na_buf_free(&w);
}

void na_observe_diplo_tech_trade(
int faction_id, int faction_id_tgt, int tech_id, int price, int accept, int applied) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum
    || faction_id_tgt <= 0 || faction_id_tgt >= MaxPlayerNum) {
        return;
    }
    NaBuf w;
    na_buf_init(&w);
    na_write_head(&w, "diplo.tech_trade", "turn", faction_id);
    na_write_metrics(&w, faction_id, -1);
    na_buf_puts(&w, ",\"inputs\":{");
    na_buf_printf(&w, "\"seller_faction_id\":%d", faction_id_tgt);
    na_buf_printf(&w, ",\"tech_id\":%d", tech_id);
    na_buf_printf(&w, ",\"price\":%d", price);
    na_buf_printf(&w, ",\"energy_reserves\":%d", Factions[faction_id].energy_credits);
    na_buf_puts(&w, "}");
    na_buf_printf(&w, ",\"native_choice\":{\"accept\":%d}", accept ? 1 : 0);
    na_buf_puts(&w, ",\"tier\":\"deterministic\",\"applied\":\"");
    na_buf_puts(&w, applied ? "native" : "none");
    na_buf_puts(&w, "\"}");
    na_log_record(&w);
    na_buf_free(&w);
}

void na_observe_diplo_energy_loan(int faction_id, int faction_id_tgt,
int score, int amount, int turns, int payment, int available_income, int accept, int applied) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum
    || faction_id_tgt <= 0 || faction_id_tgt >= MaxPlayerNum) {
        return;
    }
    NaBuf w;
    na_buf_init(&w);
    na_write_head(&w, "diplo.energy_loan", "turn", faction_id);
    na_write_metrics(&w, faction_id, -1);
    na_buf_puts(&w, ",\"inputs\":{");
    na_buf_printf(&w, "\"lender_faction_id\":%d", faction_id_tgt);
    na_buf_printf(&w, ",\"score\":%d", score);
    na_buf_printf(&w, ",\"amount\":%d", amount);
    na_buf_printf(&w, ",\"turns\":%d", turns);
    na_buf_printf(&w, ",\"payment\":%d", payment);
    na_buf_printf(&w, ",\"available_income\":%d", available_income);
    na_buf_puts(&w, "}");
    na_buf_printf(&w, ",\"native_choice\":{\"accept\":%d}", accept ? 1 : 0);
    na_buf_puts(&w, ",\"tier\":\"deterministic\",\"applied\":\"");
    na_buf_puts(&w, applied ? "native" : "none");
    na_buf_puts(&w, "\"}");
    na_log_record(&w);
    na_buf_free(&w);
}

void na_observe_diplo_base_swap(int faction_id, int faction_id_tgt,
int base_id, int cost, int committed_hurry, int accept, int applied) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum
    || faction_id_tgt <= 0 || faction_id_tgt >= MaxPlayerNum
    || base_id < 0 || base_id >= *BaseCount) {
        return;
    }
    NaBuf w;
    na_buf_init(&w);
    na_write_head(&w, "diplo.base_swap", "turn", faction_id);
    na_write_metrics(&w, faction_id, -1);
    na_buf_puts(&w, ",\"inputs\":{");
    na_buf_printf(&w, "\"seller_faction_id\":%d", faction_id_tgt);
    na_buf_printf(&w, ",\"base_id\":%d", base_id);
    na_buf_puts(&w, ",\"base\":\"");
    na_buf_escaped(&w, Bases[base_id].name);
    na_buf_puts(&w, "\"");
    na_buf_printf(&w, ",\"cost\":%d", cost);
    na_buf_printf(&w, ",\"energy_reserves\":%d", Factions[faction_id].energy_credits);
    na_buf_printf(&w, ",\"committed_hurry\":%d", committed_hurry);
    na_buf_puts(&w, "}");
    na_buf_printf(&w, ",\"native_choice\":{\"accept\":%d}", accept ? 1 : 0);
    na_buf_puts(&w, ",\"tier\":\"deterministic\",\"applied\":\"");
    na_buf_puts(&w, applied ? "native" : "none");
    na_buf_puts(&w, "\"}");
    na_log_record(&w);
    na_buf_free(&w);
}

/*
The side-effect-free probe: emit a world view for one base and decide nothing.

Kept as a separate entry point from na_decide_base_production rather than a flag
on it, because the two differ in every way that matters — the probe does not
touch the network, does not apply anything, and must not consume a call_seq or
prime the per-turn cache. A flag would leave one function whose contract is "does
nothing, unless" and one line of the caller deciding which.

call_seq is emitted as 0, which no real decision ever uses, so a probe line can
never be mistaken for a decision when the log is analysed.
*/
void na_observe_base_production(int base_id, int native_choice, int has_gov) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    NaBuf w;
    na_buf_init(&w);
    // Reveals the native pick: a probe is a record and touches no network.
    na_build_base_production(&w, base_id, native_choice, has_gov, 0, true);
    na_buf_puts(&w, ",\"tier\":\"probe\",\"applied\":\"none\"}");
    na_log_record(&w);
    na_buf_free(&w);
}

/*
Map a contract action id back onto the engine's item encoding.

The inverse of the ids na_write_action_space emits. Returns false for anything
that is not one of ours, which includes the case that matters: a model inventing
a plausible-looking id. That is invariant 1 — an illegal order must be impossible,
not merely unlikely — and the second half of it is the caller's membership check
against the action space, because a well-formed "unit:99" is still not buildable
in this base.
*/
/*
"Ask me later", on the wire.

Door 1 has no return value meaning that — mod_base_build takes one int and gives one back, and
na_decide_base_production's own comment says there is nowhere to park a decision and resume it.
So a deferral is not a different KIND of answer here; it is a normal answer (the engine's own
pick, applied immediately) recorded under a different TIER, with the orchestrator holding the
decision open for the agent to revise through door 2.

Why it must not fall through to the unparseable branch, even though the outcome would be
identical: `fallback_reason="unparseable action_id defer"` says the orchestrator malfunctioned.
Nothing malfunctioned. An agent read the world view and decided it wanted longer than the
engine's clock allows, and the record has to be able to tell that from a bad model day — which is
what `tier` is for. Every metric we have flows from that field.

Matched leniently on case and surrounding space, deliberately unlike the action ids around it:
those are checked against a list the engine supplied, so a near-miss is caught and reported, while
this one is checked against nothing and a near-miss would silently become "unparseable".
*/
static bool na_action_is_defer(const char* id) {
    if (!id) {
        return false;
    }
    while (*id == ' ' || *id == '\t') {
        id++;
    }
    // Lowercased by hand rather than with tolower(): no <ctype.h> dependency to inherit
    // transitively, and no locale to change the answer for an ASCII keyword on the wire.
    static const char kDefer[] = "defer";
    size_t i = 0;
    for (; i < sizeof(kDefer) - 1; i++) {
        char c = id[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != kDefer[i]) {
            return false;
        }
    }
    while (id[i] == ' ' || id[i] == '\t') {
        i++;
    }
    return id[i] == '\0';
}

static bool na_parse_item_id(const char* id, int* item) {
    if (!id) {
        return false;
    }
    int n = 0;
    if (sscanf(id, "unit:%d", &n) == 1 && n >= 0 && n < MaxProtoNum) {
        *item = n;
        return true;
    }
    if (sscanf(id, "facility:%d", &n) == 1 && n > 0 && n <= SP_ID_Last) {
        *item = -n;  // the engine encodes a facility as its negated id
        return true;
    }
    return false;
}

/*
Is `item` actually in this base's action space?

Re-runs the engine's own availability tests rather than re-parsing the JSON we
just built. The action space is generated from these calls, so asking them again
is asking the same authority the same question — and it costs a few hundred
integer comparisons, which is nothing against a network round trip.
*/
static bool na_item_is_legal(int base_id, int item) {
    int faction_id = Bases[base_id].faction_id;
    if (item >= 0) {
        return veh_avail(item, faction_id, base_id) && can_build_unit(base_id, item);
    }
    int id = -item;
    return id > 0 && id <= SP_ID_Last
        && facility_avail((FacilityId)id, faction_id, base_id, 0)
        && can_build(base_id, id);
}

/*
One base-turn, one decision.

The engine asks the same base several times per turn (see na_next_call_seq), and
each call applies its own answer. Asking the orchestrator every time would mean
paying for several model calls to settle one build and letting the last one win —
so the answer from call_seq 1 is cached and replayed for the rest of the turn.
That is also what makes "one decision record per decision" true rather than
aspirational.
*/
static int na_cached_turn[MaxBaseNum];
static int na_cached_item[MaxBaseNum];
static bool na_cached_init = false;

static bool na_cache_get(int base_id, int* item) {
    if (!na_cached_init) {
        for (int i = 0; i < MaxBaseNum; i++) {
            na_cached_turn[i] = -1;
            na_cached_item[i] = 0;
        }
        na_cached_init = true;
    }
    if (na_cached_turn[base_id] == *CurrentTurn) {
        *item = na_cached_item[base_id];
        return true;
    }
    return false;
}

static void na_cache_put(int base_id, int item) {
    na_cached_turn[base_id] = *CurrentTurn;
    na_cached_item[base_id] = item;
}

/*
The traceparent of the decision that set this base's cached item.

Kept alongside the cache rather than inside it because it answers a different question. The
cache answers "what did we decide"; this answers "which decision was that", which is what an
outcome report has to name. na_verify_base_production runs long after the decide call has
returned, so without this the divergence it detects could not be attached to anything.
*/
static char na_cached_trace[MaxBaseNum][64];

static void na_trace_put(int base_id) {
    if (base_id >= 0 && base_id < MaxBaseNum) {
        snprintf(na_cached_trace[base_id], sizeof(na_cached_trace[base_id]), "%s", na_last_trace);
    }
}

static const char* na_trace_get(int base_id) {
    if (base_id < 0 || base_id >= MaxBaseNum || !na_cached_trace[base_id][0]) {
        return "";
    }
    return na_cached_trace[base_id];
}

/*
Tell the orchestrator what the ENGINE did, which is not what the orchestrator decided.

Everything this reports is already computed and already written to na-observations.jsonl. The
orchestrator never read that file, so its picture of its own effect was absent rather than
incomplete — it could not tell an applied order from one the engine silently dropped.

BOUNDED HARD, and deliberately not on conf.na.llm_timeout_ms. A decision may block the game for as
long as an agent needs to think, because a turn-based game pausing for a player is what it
already does. Reporting what already happened has earned no such licence: it runs after the
decision, several times per base-turn, and a slow or absent collector must cost the game
approximately nothing. So the timeout is a small constant and the result is discarded — a report
that does not land is a report that does not land, and the orchestrator's own "unknown" status
covers it. Silence there is already defined as "not confirmed" rather than "fine".
*/
static const int NA_OUTCOME_TIMEOUT_MS = 250;

static void na_post_outcome(const char* json) {
    if (!json || !json[0]) {
        return;
    }
    NaBuf resp;
    if (na_http_post(llm_endpoint.c_str(), "/outcome", json, NA_OUTCOME_TIMEOUT_MS, &resp)) {
        na_buf_free(&resp);
    }
}

/*
A1: the first decision the brain actually gets to make.

Returns the item this base should build. Every failure path returns
`native_choice` — unreachable orchestrator, timeout, malformed reply, an id we
cannot parse, an id that is not legal here. That is invariant 9 stated as
control flow: there is exactly one `return` that is not the native choice, and it
is guarded by both a parse and a legality check.

The call is synchronous on the engine thread, bounded by conf.na.llm_timeout_ms.
Synchronous because the engine is not thread-safe and mod_base_build's signature
(one int in, one int out) has nowhere to park a decision and resume it later;
bounded because a turn-based game can afford a short pause and cannot afford an
open-ended one.
*/
int na_decide_base_production(int base_id, int native_choice, int has_gov) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return native_choice;
    }
    const int call_seq = na_next_call_seq(base_id);

    int cached = 0;
    if (call_seq > 1 && na_cache_get(base_id, &cached)) {
        /*
        Re-verified, because the board moves between the engine's calls.

        The decision was taken at call_seq 1; by the time it is replayed the engine
        has processed other bases, spent minerals and possibly finished a secret
        project we picked. na_item_is_legal asks the engine's own availability
        tests again, which is the only authority worth asking.

        A replay that applies what was decided needs no second record — one
        decision, one record. A replay that DIVERGES absolutely does: without this
        the log asserted "llm chose X, applied X" while the base quietly built the
        deterministic tier's answer instead, and nothing anywhere could tell you.
        That is the exact failure the state guard exists to make visible, and it
        was invisible on the adapter side.
        */
        if (na_item_is_legal(base_id, cached)) {
            return cached;
        }
        NaBuf d;
        na_buf_init(&d);
        // Reveals the native pick: this divergence report is a record only — it is
        // never posted, and the brain is not consulted on this path at all.
        na_build_base_production(&d, base_id, native_choice, has_gov, call_seq, true);
        na_buf_puts(&d, ",\"tier\":\"deterministic\",\"applied\":\"native\"");
        na_buf_printf(&d, ",\"applied_item\":%d", native_choice);
        na_buf_puts(&d, ",\"applied_item_name\":\"");
        na_buf_escaped(&d, prod_name(native_choice));
        na_buf_printf(&d, "\",\"superseded_item\":%d", cached);
        na_buf_puts(&d, ",\"fallback_reason\":\"cached choice became illegal before replay\"}");
        na_log_record(&d);
        na_buf_free(&d);
        // Forget it, so the remaining calls this turn do not each re-discover and
        // re-report the same divergence.
        na_cache_put(base_id, native_choice);
        na_history_put(base_id, native_choice, 'd');
        return native_choice;
    }

    NaBuf w;
    na_buf_init(&w);
    /*
    reveal_native = FALSE — this buffer becomes the POST body (see the comment at the
    send below: "the record and the request body are the same bytes"). The engine's own
    pick is appended to the RECORD after the call returns, so the two stay
    distinguishable: the record needs it, the request must not carry it (na-glk).
    */
    na_build_base_production(&w, base_id, native_choice, has_gov, call_seq, false);

    int applied = native_choice;
    const char* tier = "deterministic";
    const char* how = "native";
    char detail[192];
    detail[0] = '\0';

    if (w.failed) {
        snprintf(detail, sizeof(detail), "world view could not be built");
    } else {
        /*
        The record and the request body are the same bytes, and they differ only
        by the outcome fields appended after the call returns. So the object is
        closed in place, sent, then reopened by rewinding the length — rather than
        copying a world view that runs to tens of kilobytes just to add two fields.
        */
        na_write_decision_deadline(&w);  // before the close, so it is in the body AND the record
        const size_t open_len = w.len;
        na_buf_puts(&w, "}");
        NaBuf body;
        if (!w.failed && na_http_post(llm_endpoint.c_str(), "/decide", w.data,
                                      conf.na.llm_timeout_ms, &body)) {
            char action_id[64];
            int item = 0;
            if (!na_json_string(body.data, "action_id", action_id, sizeof(action_id))) {
                snprintf(detail, sizeof(detail), "no action_id in reply");
            } else if (na_action_is_defer(action_id)) {
                /*
                Deferred, not failed. `applied` and `how` are left exactly as the deterministic
                tier set them — the engine's own pick, applied now, because the game cannot wait —
                and `detail` is left EMPTY so no fallback_reason is written. Only the tier moves.
                */
                tier = "deferred";
            } else if (!na_parse_item_id(action_id, &item)) {
                snprintf(detail, sizeof(detail), "unparseable action_id %.48s", action_id);
            } else if (!na_item_is_legal(base_id, item)) {
                // The invariant-1 backstop. Worth its own detail string: an id that
                // parses but is not legal means the action space and the reply
                // disagree, which is a bug in us, not a bad model day.
                snprintf(detail, sizeof(detail), "illegal action_id %.48s", action_id);
            } else {
                applied = item;
                tier = "llm";
                how = na_json_true(body.data, "degraded") ? "llm_degraded" : "llm";
            }
            na_buf_free(&body);
        } else {
            snprintf(detail, sizeof(detail), "orchestrator unreachable or slow");
        }
        if (!w.failed) {
            w.len = open_len;
            w.data[w.len] = '\0';
        }
    }

    na_cache_put(base_id, applied);
    na_trace_put(base_id);
    na_history_put(base_id, applied, tier[0] == 'l' ? 'l' : 'd');

    // Report what the engine was handed. Sent before the record is closed below so the two
    // cannot disagree about what was applied — they are built from the same locals.
    {
        NaBuf o;
        na_buf_init(&o);
        na_buf_printf(&o, "{\"traceparent\":\"%s\"", na_trace_get(base_id));
        na_buf_printf(&o, ",\"run_id\":\"%s\"", na_run_id());
        na_buf_puts(&o, ",\"surface_id\":\"base.production\",\"event\":\"applied\"");
        na_buf_printf(&o, ",\"turn\":%d,\"base_id\":%d", *CurrentTurn, base_id);
        na_buf_puts(&o, ",\"base\":\"");
        na_buf_escaped(&o, Bases[base_id].name);
        na_buf_printf(&o, "\",\"tier\":\"%s\",\"applied\":\"%s\"", tier, how);
        na_buf_printf(&o, ",\"applied_item\":%d", applied);
        na_buf_puts(&o, ",\"applied_item_name\":\"");
        na_buf_escaped(&o, prod_name(applied));
        na_buf_puts(&o, "\"");
        if (detail[0]) {
            na_buf_puts(&o, ",\"fallback_reason\":\"");
            na_buf_escaped(&o, detail);
            na_buf_puts(&o, "\"");
        }
        na_buf_puts(&o, "}");
        if (!o.failed) {
            na_post_outcome(o.data);
        }
        na_buf_free(&o);
    }

    /*
    The native pick joins the RECORD here, after the request has gone. Withheld from the
    body above and restored now, so "llm chose X, applied Y" still has the deterministic
    tier's answer to be measured against while the brain never saw it (na-glk).
    */
    na_write_native_choice(&w, native_choice);
    na_buf_printf(&w, ",\"tier\":\"%s\",\"applied\":\"%s\"", tier, how);
    na_buf_printf(&w, ",\"applied_item\":%d", applied);
    na_buf_puts(&w, ",\"applied_item_name\":\"");
    na_buf_escaped(&w, prod_name(applied));
    na_buf_puts(&w, "\"");
    if (detail[0]) {
        na_buf_puts(&w, ",\"fallback_reason\":\"");
        na_buf_escaped(&w, detail);
        na_buf_puts(&w, "\"");
    }
    na_buf_puts(&w, "}");
    na_log_record(&w);
    na_buf_free(&w);
    return applied;
}

/*
Did the engine actually keep what we handed it?

Every gate in this file is a check we thought to write: the id parses, tech_avail says yes,
society_avail says yes, the faction can afford it. That catches the failures we anticipated. It
cannot catch the ones we did not — a rule nobody encoded here, an engine path that overwrites
queue_items[0] after mod_base_change, a retool interaction, a later hook with its own opinion.
Those are exactly the cases where the record says "llm chose X, applied X" while the base builds
something else, and nothing anywhere can tell you.

So this asks a different question from all the gates: not "should the engine accept this" but
"did it". Read the state back after the apply and compare it against what was decided. That
needs no knowledge of WHY a choice was dropped, which is the point — it is the one check that
covers rules we have not learned yet.

Silent when they agree, which is almost always. A divergence gets its own compact record rather
than being folded into the decision record, because by the time this runs that record is already
written and sent — and because a divergence genuinely is a second event: the decision happened,
then something undid it.

The cache is updated to what the engine actually has, so the remaining calls this base-turn do
not each rediscover and re-report the same divergence. mod_base_reset is hooked at eleven call
sites; without that, one dropped choice would be eleven identical records.
*/
void na_verify_base_production(int base_id) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    int intended = 0;
    if (!na_cache_get(base_id, &intended)) {
        // Nothing was decided for this base this turn, so there is nothing to have diverged
        // from. A base the LLM tier never touched is not this function's business.
        return;
    }
    BASE& base = Bases[base_id];
    const int actual = base.item();
    if (actual == intended) {
        return;
    }

    FILE* lf = na_log_open();
    if (lf) {
        fprintf(lf, "{\"surface_id\":\"base.production\",\"engine\":\"thinker\"");
        fprintf(lf, ",\"scope\":\"base\",\"turn\":%d,\"base_id\":%d", *CurrentTurn, base_id);
        fputs(",\"base\":\"", lf);
        na_write_escaped(lf, base.name);
        fprintf(lf, "\",\"event\":\"divergence\",\"intended_item\":%d", intended);
        fputs(",\"intended_item_name\":\"", lf);
        na_write_escaped(lf, prod_name(intended));
        fprintf(lf, "\",\"applied_item\":%d", actual);
        fputs(",\"applied_item_name\":\"", lf);
        na_write_escaped(lf, prod_name(actual));
        // Deliberately not a "reason": we do not know one. Naming a cause we have not
        // established is how a guess becomes a fact in someone's analysis three months later.
        fputs("\",\"fallback_reason\":\"engine did not keep the applied item\"}\n", lf);
        fflush(lf);
    }

    /*
    The same divergence, sent rather than only filed. This is the single most valuable thing the
    orchestrator can learn and the one it could least infer: every gate upstream said yes, and
    the base is building something else anyway.

    Reported BEFORE the cache is overwritten below, so the traceparent still names the decision
    that was diverged from rather than the correction.
    */
    {
        NaBuf o;
        na_buf_init(&o);
        na_buf_printf(&o, "{\"traceparent\":\"%s\"", na_trace_get(base_id));
        na_buf_printf(&o, ",\"run_id\":\"%s\"", na_run_id());
        na_buf_puts(&o, ",\"surface_id\":\"base.production\",\"event\":\"divergence\"");
        na_buf_printf(&o, ",\"turn\":%d,\"base_id\":%d", *CurrentTurn, base_id);
        na_buf_puts(&o, ",\"base\":\"");
        na_buf_escaped(&o, base.name);
        na_buf_printf(&o, "\",\"intended_item\":%d", intended);
        na_buf_puts(&o, ",\"intended_item_name\":\"");
        na_buf_escaped(&o, prod_name(intended));
        na_buf_printf(&o, "\",\"applied_item\":%d", actual);
        na_buf_puts(&o, ",\"applied_item_name\":\"");
        na_buf_escaped(&o, prod_name(actual));
        // Same discipline as the record: we do not know WHY, and naming a cause we have not
        // established is how a guess becomes a fact in someone's analysis three months later.
        na_buf_puts(&o, "\",\"fallback_reason\":\"engine did not keep the applied item\"}");
        if (!o.failed) {
            na_post_outcome(o.data);
        }
        na_buf_free(&o);
    }

    na_cache_put(base_id, actual);
    na_history_put(base_id, actual, 'd');
}


/*
The menu-to-session transition, found by disassembling terranx.exe.

GameHalted (0x68F21C) is written in seven places; only 0x58F4D8 and 0x5ADCE4 clear
it. The 0x58F4D8 write is the last statement of a two-argument function at 0x58F450
which does teardown, calls 0x58F2F0(1, arg2), and un-halts only if that succeeds.
Poking GameHalted directly - which is what the first autoload attempt did - performs
the last line of that function and skips everything else, which is exactly why the
state loaded but the game stayed on the menu.

0x58F2F0 sets GameHalted=1 itself and does timing/seed initialisation; it does not
read a savegame. So the order is load_daemon first, then this.

Argument meanings are not yet known. arg1 gates a teardown block, so it plausibly
distinguishes starting fresh from replacing a running game. Exposed through the
command channel rather than hardcoded so the pair can be found by experiment against
a live game instead of a rebuild per guess.
*/
typedef int(__cdecl *Fna_enter_game)(int, int);
static Fna_enter_game na_enter_game = (Fna_enter_game)0x58F450;

/*
The real transition, read off the engine's own replay/undo path at 0x5ADCD0:

    load_daemon(filename, 0)   // note flag 0, not 1
    call 0x5FD120              // cdecl, no arguments
    GameHalted = 0

That is a complete load-and-resume the engine performs on itself, which makes it a
far better model than 0x58F450 - that one un-halts but also raises the engine's own
load prompt, because it expects to drive the load rather than be handed loaded state.

The instruction after the GameHalted write (call 0x616200 with ecx pointing at a stack
local) is a local object's cleanup, not part of the transition, so it is not
replicated here.
*/
// Set by the window procedure; used for posted input from anywhere in this file.
static volatile HWND na_input_hwnd = NULL;

typedef void(__cdecl *Fna_post_load)();
static Fna_post_load na_post_load = (Fna_post_load)0x5FD120;

/*
Display/subsystem init from 0x58F450's tail (0x50F440, 0x6169D0, 0x616950 with
ecx=0x9B90D8) was tried here and had no effect: state loaded, display stayed on the
startup screen. Removed rather than left dead. The working approach does not need it,
because the engine has already brought the display up by the time we load.
*/

/*
The researchable-tech action space.

tech_avail is the engine's OWN availability test (tech.h:10) - deliberately not a
hand-rolled prerequisite check. base.production shipped with can_build_unit, which looks
like an availability test and is not, and offered 125 impossible options as a result. Use
what the engine uses.

CTech carries the AI's own valuation weights (AI_growth / AI_tech / AI_wealth / AI_power).
Those are included on purpose: they are what the deterministic tier would use, so exposing
them lets the brain see the native reasoning it is being asked to improve on, and lets a
reviewer tell a considered disagreement from a coin flip.
*/
static void na_write_tech_action_space(NaBuf* w, int faction_id) {
    int count = 0;
    /*
    Cost is per-tech ONLY under Thinker's revised_tech_cost house rule (tech.cpp:294); stock
    SMAC charges the same for whichever tech is next (tech.cpp:308 asserts exactly that). So a
    per-option turns figure is emitted when it can differ and omitted when it cannot — a column
    of identical numbers invites a brain to compare options on a difference that does not exist.
    */
    const int rate = mod_tech_rate(faction_id);
    const int banked = Factions[faction_id].tech_accumulated;
    const bool per_tech = conf.revised_tech_cost && !*MultiplayerActive;
    na_buf_puts(w, ",\"action_space\":[");
    for (int id = 0; id < MaxTechnologyNum; id++) {
        if (!tech_avail(id, faction_id)) {
            continue;
        }
        if (count++) { na_buf_puts(w, ","); }
        na_buf_printf(w, "{\"id\":\"tech:%d\",\"action\":\"", id);
        na_buf_escaped(w, Tech[id].name);
        na_buf_puts(w, "\",\"category\":\"tech\"");
        na_buf_printf(w, ",\"ai_weights\":{\"growth\":%d,\"tech\":%d,\"wealth\":%d,\"power\":%d}",
                Tech[id].AI_growth, Tech[id].AI_tech, Tech[id].AI_wealth, Tech[id].AI_power);
        if (per_tech && rate > 0) {
            int cost = tech_alt_cost(id, faction_id);
            int left = cost - banked;
            if (left < 0) { left = 0; }
            na_buf_printf(w, ",\"cost\":%d,\"turns_to_complete\":%d",
                          cost, (left + rate - 1) / rate);
        }
        na_buf_puts(w, "}");
    }
    na_buf_printf(w, "],\"action_space_size\":%d", count);
}

/*
The faction.tech world view, up to but not including the outcome fields.

Split out of na_observe_faction_tech for the same reason na_build_base_production is split
out: the observe path and the decide path must send byte-identical world views, or a record
written by one is not comparable with a record written by the other. One builder, two callers,
and the only difference between their records is the tier/applied tail each appends.

Leaves the JSON object OPEN. The caller closes it, because the decide path sends the open
buffer as a request body and then reopens it to append what came back.
*/
/*
The engine's own research target, as two fields. Same split and same reason as
na_write_native_choice — see na_build_base_production for why the decide path withholds it.
*/
static void na_write_native_tech(NaBuf* w, int native_choice) {
    na_buf_printf(w, ",\"native_choice\":%d", native_choice);
    na_buf_puts(w, ",\"native_choice_name\":\"");
    if (native_choice >= 0 && native_choice < MaxTechnologyNum) {
        na_buf_escaped(w, Tech[native_choice].name);
    }
    na_buf_puts(w, "\"");
}

static void na_build_faction_tech(NaBuf* w, int faction_id, int native_choice,
                                  bool reveal_native) {
    Faction& plr = Factions[faction_id];
    na_write_head(w, "faction.tech", "turn", faction_id);

    // Faction research and economic state - categories 1 and 4 of the input checklist.
    na_write_metrics(w, faction_id, -1);
    const int rate = mod_tech_rate(faction_id);
    na_buf_printf(w, ",\"tech_accumulated\":%d", plr.tech_accumulated);
    na_buf_printf(w, ",\"tech_rate\":%d", rate);

    /*
    Whether this is a fresh choice or a probe of one already running — and how long it binds.

    Research is not production. Production is re-decided every turn, so a choice there is
    cheap to revisit. tech_selection fires only when tech_research_id < 0, i.e. when nothing
    is being researched (tech.cpp:233), so a real selection COMMITS the faction until the
    tech completes. Switching mid-research is possible and is not what players normally do.

    None of that was in the world view. It carried accumulated points and a rate and no cost,
    so a decision that binds the faction for several turns looked indistinguishable from a
    one-turn pick — and a brain asked whether this "genuinely sets direction for future turns"
    had nothing to answer with. Measured: it issued no directive on ten consecutive runs.

    research_state is the honest signal. The probe passes the CURRENT target as native_choice,
    so an in_progress record is a serialiser test rather than a decision, and a reader has to
    be able to tell those apart.
    */
    const bool idle = plr.tech_research_id < 0;
    na_buf_printf(w, ",\"research_state\":\"%s\"", idle ? "idle" : "in_progress");
    if (!idle && plr.tech_research_id < MaxTechnologyNum) {
        na_buf_printf(w, ",\"current_research\":%d,\"current_research_name\":\"",
                      plr.tech_research_id);
        na_buf_escaped(w, Tech[plr.tech_research_id].name);
        na_buf_puts(w, "\"");
    }
    na_buf_printf(w, ",\"tech_cost\":%d", plr.tech_cost);
    if (rate > 0 && plr.tech_cost > 0) {
        int left = plr.tech_cost - plr.tech_accumulated;
        if (left < 0) { left = 0; }
        na_buf_printf(w, ",\"turns_to_complete\":%d", (left + rate - 1) / rate);
    }

    if (reveal_native) {
        na_write_native_tech(w, native_choice);
    }

    na_write_tech_action_space(w, faction_id);
}

void na_observe_faction_tech(int faction_id, int native_choice) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    // Reveals the native pick: a probe is a record and touches no network.
    na_build_faction_tech(w, faction_id, native_choice, true);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

/*
Is `tech_id` actually in this faction's action space?

tech_avail is the same call na_write_tech_action_space filters on, so this asks the engine the
same question that produced the options — the invariant-1 backstop, not a reconstruction of it.
*/
static bool na_tech_is_legal(int faction_id, int tech_id) {
    return tech_id >= 0 && tech_id < MaxTechnologyNum && tech_avail(tech_id, faction_id);
}

static bool na_parse_tech_id(const char* id, int* tech) {
    int n = 0;
    if (id && sscanf(id, "tech:%d", &n) == 1 && n >= 0 && n < MaxTechnologyNum) {
        *tech = n;
        return true;
    }
    return false;
}

/*
faction.tech, decided rather than observed.

Same three gates as base.production, and they are the whole of what makes this safe: the reply
must parse as an id this adapter mints, the tech must pass the engine's OWN availability test,
and the exchange is bounded by llm_timeout_ms. Every failure applies the deterministic tier's
answer and records why, so an unreachable orchestrator costs a research choice, never a turn
(invariant 9).

No call-seq cache here, unlike base.production, and that is a real difference rather than an
omission. The engine asks a base for production several times per turn, so that path needs a
cache to keep one decision from becoming several records. mod_tech_selection fires only when
tech_research_id < 0 (tech.cpp:233) — once per research cycle, not once per turn — so the
question is asked once and answered once by construction.

That same fact is why this decision is worth more than a production pick: it COMMITS the
faction until the tech completes. The world view says so via research_state and
turns_to_complete, and this is the call that makes the commitment real.
*/
int na_decide_faction_tech(int faction_id, int native_choice) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return native_choice;
    }

    NaBuf w;
    na_buf_init(&w);
    // reveal_native = FALSE: this buffer becomes the POST body. The native target is
    // appended to the RECORD after the call returns (na-glk).
    na_build_faction_tech(&w, faction_id, native_choice, false);

    int applied = native_choice;
    const char* tier = "deterministic";
    const char* how = "native";
    char detail[192];
    detail[0] = '\0';

    if (w.failed) {
        snprintf(detail, sizeof(detail), "world view could not be built");
    } else {
        // Closed in place, sent, then reopened by rewinding the length — the record and the
        // request body are the same bytes and differ only by the tail appended after the call.
        na_write_decision_deadline(&w);  // before the close, so it is in the body AND the record
        const size_t open_len = w.len;
        na_buf_puts(&w, "}");
        NaBuf body;
        if (!w.failed && na_http_post(llm_endpoint.c_str(), "/decide", w.data,
                                      conf.na.llm_timeout_ms, &body)) {
            char action_id[64];
            int tech_id = 0;
            if (!na_json_string(body.data, "action_id", action_id, sizeof(action_id))) {
                snprintf(detail, sizeof(detail), "no action_id in reply");
            } else if (na_action_is_defer(action_id)) {
                /*
                Deferred, not failed. `applied` and `how` are left exactly as the deterministic
                tier set them — the engine's own pick, applied now, because the game cannot wait —
                and `detail` is left EMPTY so no fallback_reason is written. Only the tier moves.
                */
                tier = "deferred";
            } else if (!na_parse_tech_id(action_id, &tech_id)) {
                snprintf(detail, sizeof(detail), "unparseable action_id %.48s", action_id);
            } else if (!na_tech_is_legal(faction_id, tech_id)) {
                snprintf(detail, sizeof(detail), "illegal action_id %.48s", action_id);
            } else {
                applied = tech_id;
                tier = "llm";
                how = na_json_true(body.data, "degraded") ? "llm_degraded" : "llm";
            }
            na_buf_free(&body);
        } else {
            snprintf(detail, sizeof(detail), "orchestrator unreachable or slow");
        }
        if (!w.failed) {
            w.len = open_len;
            w.data[w.len] = '\0';
        }
    }

    // The native target joins the RECORD here, after the request has gone (na-glk).
    na_write_native_tech(&w, native_choice);
    na_buf_printf(&w, ",\"tier\":\"%s\",\"applied\":\"%s\"", tier, how);
    na_buf_printf(&w, ",\"applied_item\":%d", applied);
    na_buf_puts(&w, ",\"applied_item_name\":\"");
    if (applied >= 0 && applied < MaxTechnologyNum) {
        na_buf_escaped(&w, Tech[applied].name);
    }
    na_buf_puts(&w, "\"");
    if (detail[0]) {
        na_buf_puts(&w, ",\"fallback_reason\":\"");
        na_buf_escaped(&w, detail);
        na_buf_puts(&w, "\"");
    }
    na_buf_puts(&w, "}");
    na_log_record(&w);
    na_buf_free(&w);
    return applied;
}

/*
Social engineering. field/model describe the change the deterministic tier settled on, or
field < 0 for "no change this turn" — which is a real decision and is recorded as one
rather than as an absence.
*/
/*
The engine's own SE proposal, as three fields. `upheaval_cost` travels WITH it and is
withheld with it: it is the cost of the native move specifically, not of the options in
the action space, so leaving it behind would hand the brain a priced hint at the answer
while the answer itself was withheld. Nothing on the orchestrator side reads it
(measured — zero references in the Python), so it is record context, which is where it
now stays on the decide path.
*/
static void na_write_native_se(NaBuf* w, int field, int model, int cost) {
    if (field >= 0 && field < MaxSocialCatNum && model >= 0 && model < MaxSocialModelNum) {
        na_buf_printf(w, ",\"native_choice\":\"se:%d:%d\"", field, model);
        na_buf_puts(w, ",\"native_choice_name\":\"");
        na_buf_escaped(w, SocialField[field].field_name);
        na_buf_puts(w, " -> ");
        na_buf_escaped(w, SocialField[field].soc_name[model]);
        na_buf_printf(w, "\",\"upheaval_cost\":%d", cost);
    } else {
        na_buf_puts(w, ",\"native_choice\":\"se:none\",\"native_choice_name\":\"No change\"");
        na_buf_puts(w, ",\"upheaval_cost\":0");
    }
}

static void na_build_faction_se(NaBuf* w, int faction_id, int field, int model, int cost,
                                bool reveal_native) {
    Faction& plr = Factions[faction_id];
    const int* current = &plr.SE_Politics;
    na_write_head(w, "faction.se", "turn", faction_id);

    // Current settings, by name rather than index — an index means nothing in a prompt.
    na_buf_puts(w, ",\"current\":{");
    for (int f = 0; f < MaxSocialCatNum; f++) {
        int m = current[f];
        if (f) { na_buf_puts(w, ","); }
        na_buf_puts(w, "\"");
        na_buf_escaped(w, SocialField[f].field_name);
        na_buf_puts(w, "\":\"");
        if (m >= 0 && m < MaxSocialModelNum) {
            na_buf_escaped(w, SocialField[f].soc_name[m]);
        }
        na_buf_puts(w, "\"");
    }
    na_buf_puts(w, "}");

    na_write_metrics(w, faction_id, -1);

    /*
    The action space: every (field, model) the faction may legally adopt.

    Excluded, not flagged: models whose prerequisite tech is unresearched, and the model
    already in force for that field. Faction-prohibited models are excluded too — factions
    are forbidden certain values, and that is a rule the action space must enforce because
    grounding only advises.
    */
    int count = 0;
    na_buf_puts(w, ",\"action_space\":[{\"id\":\"se:none\",\"action\":\"No change\",\"category\":\"se\"}");
    count++;
    for (int f = 0; f < MaxSocialCatNum; f++) {
        for (int m = 0; m < MaxSocialModelNum; m++) {
            if (m == current[f]) {
                continue;
            }
            int preq = SocialField[f].soc_preq_tech[m];
            if (preq >= 0 && !has_tech(preq, faction_id)) {
                continue;
            }
            // Factions are forbidden specific values; the action space must enforce that,
            // because grounding advises and only the action space binds.
            if (MFactions[faction_id].soc_opposition_category == f
            && MFactions[faction_id].soc_opposition_model == m) {
                continue;
            }
            count++;
            /*
            "name" is the MODEL name alone — "Police State", not "Politics -> Police State".

            It has to match the label in the datalinks graph, because retrieval looks facts up by
            action name. The composed form read better in a log and silently matched nothing, so
            this surface had no grounding in the real pipeline even though hand-feeding the model
            name proved the facts were there. The stability harness caught it; a per-decision
            record could not, because "no facts retrieved" looks identical to "nothing to retrieve".

            The category travels as its own field, which is where a consumer that wants the
            composed form should build it from.
            */
            na_buf_printf(w, ",{\"id\":\"se:%d:%d\",\"action\":\"", f, m);
            na_buf_escaped(w, SocialField[f].soc_name[m]);
            na_buf_puts(w, "\",\"field\":\"");
            na_buf_escaped(w, SocialField[f].field_name);
            na_buf_puts(w, "\",\"category\":\"se\",\"effects\":{");
            /*
            The effect deltas, without which this is not a decidable comparison — the same
            mistake as shipping build options without cost. "Democratic" tells the brain
            nothing; "+2 efficiency, +2 growth, -1 support" is the actual choice.

            Only non-zero entries are emitted: eleven fields per model, mostly zero, and a
            wall of zeros costs tokens while hiding the two numbers that matter.
            */
            static const char* eff_names[MaxSocialEffectNum] = {
                "economy", "efficiency", "support", "talent", "morale", "police",
                "growth", "planet", "probe", "industry", "research"
            };
            int shown = 0;
            for (int e = 0; e < MaxSocialEffectNum; e++) {
                int v = SocialField[f].soc_effect[m].values[e];
                if (!v) {
                    continue;
                }
                if (shown++) { na_buf_puts(w, ","); }
                na_buf_printf(w, "\"%s\":%d", eff_names[e], v);
            }
            na_buf_puts(w, "}");

            /*
            Per-option upheaval cost, and affordability derived from it.

            Without this the action space was not decidable: every option looked free, so the only
            thing distinguishing "adopt Free Market" from "adopt Green" was the effect deltas, and
            a faction with 60 credits could be told to buy a 200-credit change. The engine computes
            the cost from the WHOLE proposed category set, not from the single field being changed,
            so it has to be asked once per candidate rather than derived from a table.

            Built the same way mod_social_ai builds its own candidate (faction.cpp:1348): copy the
            current category block, then overwrite the one field.

            Computed here rather than left to the brain, on the same reasoning as the production
            turn estimates: a model that misreads a state value still decides correctly when the
            derived number is handed to it, and reasons confidently from a fabricated one when it
            is not.
            */
            CSocialCategory candidate;
            memcpy(&candidate, &plr.SE_Politics, sizeof(candidate));
            candidate.models[f] = m;
            int upheaval = social_upheaval(faction_id, &candidate);
            na_buf_printf(w, ",\"cost\":%d,\"cost_unit\":\"credits\"", upheaval);
            na_buf_printf(w, ",\"affordable\":%s",
                    upheaval <= plr.energy_credits ? "true" : "false");
            na_buf_puts(w, "}");
        }
    }
    na_buf_printf(w, "],\"action_space_size\":%d", count);

    if (reveal_native) {
        na_write_native_se(w, field, model, cost);
    }
}

void na_observe_faction_se(int faction_id, int field, int model, int cost) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    // Reveals the native pick: a probe is a record and touches no network.
    na_build_faction_se(w, faction_id, field, model, cost, true);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

static bool na_parse_se_id(const char* id, int* field, int* model) {
    if (!id) {
        return false;
    }
    if (strcmp(id, "se:none") == 0) {
        *field = -1;
        *model = -1;
        return true;
    }
    int f = 0;
    int m = 0;
    if (sscanf(id, "se:%d:%d", &f, &m) == 2
    && f >= 0 && f < MaxSocialCatNum && m >= 0 && m < MaxSocialModelNum) {
        *field = f;
        *model = m;
        return true;
    }
    return false;
}

/*
faction.se, decided rather than observed.

Four gates here rather than base.production's three, because this surface SPENDS.

Parse, then society_avail — the engine's own test, and deliberately not the checks the action
space makes for itself. Those two are supposed to agree; this is the one that binds, so an
order can only do what the engine would have allowed.

Then affordability, which is the gate the other surfaces do not need. social_upheaval is
computed against the WHOLE proposed category set rather than the single field being changed,
so it has to be asked about the brain's choice specifically — the cost of the deterministic
tier's candidate says nothing about the cost of a different one. A change the faction cannot
afford is one the engine would refuse, and letting it through would produce a record saying
"llm chose X, applied X" while the faction quietly changed nothing. That divergence is exactly
what base.production's re-verification exists to catch, and it is cheaper to prevent here.

The caller applies. This function decides and records; it does not touch energy_credits or
pending. Debiting in two places is how a faction ends up paying twice or paying nothing, and
faction.cpp already does it correctly for whatever choice it is handed.

"se:none" is a legal answer and a real decision, not an absence — a brain that judges the
upheaval not worth paying this turn has decided something, and coverage counts what fired.
*/
void na_decide_faction_se(int faction_id, int* field, int* model) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum || !field || !model) {
        return;
    }
    Faction& plr = Factions[faction_id];

    const int native_field = *field;
    const int native_model = *model;
    int native_cost = 0;
    if (native_field >= 0 && native_field < MaxSocialCatNum) {
        CSocialCategory native_soc;
        memcpy(&native_soc, &plr.SE_Politics, sizeof(native_soc));
        native_soc.models[native_field] = native_model;
        native_cost = social_upheaval(faction_id, &native_soc);
    }

    NaBuf w;
    na_buf_init(&w);
    // reveal_native = FALSE: this buffer becomes the POST body. The native proposal is
    // appended to the RECORD after the call returns (na-glk).
    na_build_faction_se(&w, faction_id, native_field, native_model, native_cost, false);

    int applied_field = native_field;
    int applied_model = native_model;
    const char* tier = "deterministic";
    const char* how = "native";
    char detail[192];
    detail[0] = '\0';

    if (w.failed) {
        snprintf(detail, sizeof(detail), "world view could not be built");
    } else {
        na_write_decision_deadline(&w);  // before the close, so it is in the body AND the record
        const size_t open_len = w.len;
        na_buf_puts(&w, "}");
        NaBuf body;
        if (!w.failed && na_http_post(llm_endpoint.c_str(), "/decide", w.data,
                                      conf.na.llm_timeout_ms, &body)) {
            char action_id[64];
            int f = -1;
            int m = -1;
            if (!na_json_string(body.data, "action_id", action_id, sizeof(action_id))) {
                snprintf(detail, sizeof(detail), "no action_id in reply");
            } else if (na_action_is_defer(action_id)) {
                /*
                Deferred, not failed. `applied` and `how` are left exactly as the deterministic
                tier set them — the engine's own pick, applied now, because the game cannot wait —
                and `detail` is left EMPTY so no fallback_reason is written. Only the tier moves.
                */
                tier = "deferred";
            } else if (!na_parse_se_id(action_id, &f, &m)) {
                snprintf(detail, sizeof(detail), "unparseable action_id %.48s", action_id);
            } else if (f >= 0 && !society_avail(f, m, faction_id)) {
                snprintf(detail, sizeof(detail), "illegal action_id %.48s", action_id);
            } else {
                bool ok = true;
                if (f >= 0) {
                    CSocialCategory soc;
                    memcpy(&soc, &plr.SE_Politics, sizeof(soc));
                    soc.models[f] = m;
                    const int cost = social_upheaval(faction_id, &soc);
                    if (plr.energy_credits <= cost) {
                        ok = false;
                        snprintf(detail, sizeof(detail),
                                 "upheaval costs %d, reserves %d", cost, plr.energy_credits);
                    }
                }
                if (ok) {
                    applied_field = f;
                    applied_model = m;
                    tier = "llm";
                    how = na_json_true(body.data, "degraded") ? "llm_degraded" : "llm";
                }
            }
            na_buf_free(&body);
        } else {
            snprintf(detail, sizeof(detail), "orchestrator unreachable or slow");
        }
        if (!w.failed) {
            w.len = open_len;
            w.data[w.len] = '\0';
        }
    }

    // The native proposal joins the RECORD here, after the request has gone (na-glk).
    na_write_native_se(&w, native_field, native_model, native_cost);
    na_buf_printf(&w, ",\"tier\":\"%s\",\"applied\":\"%s\"", tier, how);
    if (applied_field >= 0 && applied_field < MaxSocialCatNum) {
        na_buf_printf(&w, ",\"applied_item\":\"se:%d:%d\"", applied_field, applied_model);
        na_buf_puts(&w, ",\"applied_item_name\":\"");
        na_buf_escaped(&w, SocialField[applied_field].field_name);
        na_buf_puts(&w, " -> ");
        na_buf_escaped(&w, SocialField[applied_field].soc_name[applied_model]);
        na_buf_puts(&w, "\"");
    } else {
        na_buf_puts(&w, ",\"applied_item\":\"se:none\",\"applied_item_name\":\"No change\"");
    }
    if (detail[0]) {
        na_buf_puts(&w, ",\"fallback_reason\":\"");
        na_buf_escaped(&w, detail);
        na_buf_puts(&w, "\"");
    }
    na_buf_puts(&w, "}");
    na_log_record(&w);
    na_buf_free(&w);

    *field = applied_field;
    *model = applied_model;
}

/*
Hurry production: spend energy credits to finish the current item immediately.

The action space is two options, so the whole decision quality lives in the numbers attached to
them. Reports the cost in credits, what is left to build, the reserve available, and how long the
item takes if left alone — because "hurry for 84 credits" is only decidable against "or wait three
turns" and "we hold 139".

Cost is recomputed from the PRE-decision minerals, passed in by the caller. Recomputing after the
fact would be wrong whenever the item was actually hurried: hurry_item() moves
minerals_accumulated, so the cost of a purchase already made would come back as zero.
*/
/*
`native_hurried` is a tri-state here: > 0 hurried, 0 declined, and < 0 "not yet asked".

The decide path runs BEFORE the deterministic tier, so at that point there is no native choice
to report. It passes < 0 and native_choice is omitted rather than defaulted, because defaulting
it to "hurry:none" would put a fabricated answer in front of the brain — absent reads as "not
determined", false reads as "the engine decided not to".
*/
/*
The hurry terms, derived in exactly one place.

What may be rushed and what it costs was worked out independently in three functions — the
emitter that offers the option, the gate that accepts it, and briefly an audit that compared
the two. They were not even written the same way: the emitter measured from the caller's
`minerals_before`, the gate from the live `minerals_accumulated`. Those agree at the instant a
decision is made and there is no reason they had to.

Auditing for that drift was the wrong instinct. A check that the two agree can only ever fail
after someone has already introduced the bug, and only if the audit happens to run; deriving it
once means they cannot disagree. Prefer the version with no failure mode over the version with
a detector.

`remaining` comes back clamped at zero. Every caller guards on it being positive anyway, and a
negative "minerals still needed" is not a quantity anyone should have to reason about.
*/
static bool na_hurry_terms(int base_id, int item, int minerals, int credits,
                           int* total_out, int* remaining_out, int* cost_out) {
    const int total = mineral_cost(base_id, item);
    int remaining = total - minerals;
    if (remaining < 0) {
        remaining = 0;
    }
    const int cost = hurry_cost(base_id, item, remaining);
    if (total_out) {
        *total_out = total;
    }
    if (remaining_out) {
        *remaining_out = remaining;
    }
    if (cost_out) {
        *cost_out = cost;
    }
    return Bases[base_id].can_hurry_item() && cost > 0 && cost <= credits;
}

static void na_build_base_hurry(NaBuf* w, int base_id, int item, int minerals_before,
                                int credits_before, int native_hurried) {
    BASE& base = Bases[base_id];
    const int faction_id = base.faction_id;

    int total = 0;
    int remaining = 0;
    int cost = 0;
    const bool affordable_terms = na_hurry_terms(base_id, item, minerals_before,
                                                 credits_before, &total, &remaining, &cost);
    const int surplus = base.mineral_surplus;
    const int turns_if_waiting =
        surplus > 0 && remaining > 0 ? (remaining + surplus - 1) / surplus : 0;

    na_write_head(w, "base.hurry", "base", faction_id);
    na_buf_printf(w, ",\"base_id\":%d", base_id);
    na_buf_puts(w, ",\"base\":\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"");

    na_buf_puts(w, ",\"item\":\"");
    na_buf_escaped(w, prod_name(item));
    na_buf_puts(w, "\"");

    /*
    The entity this decision is ABOUT, as opposed to the entities it chooses between.

    Retrieval keys off action labels, which works for base.production ("Colony Pod" is
    a node in the datalinks) and retrieves nothing at all here: this surface offers
    "Hurry production" and "Do not hurry", and neither is in any graph. Measured, that
    left base.hurry the least grounded surface we have. The item being hurried is the
    subject, and naming it is the adapter's job — the orchestrator must not go digging
    through an engine's own field layout to guess (invariant 2).
    */
    na_buf_puts(w, ",\"subjects\":[\"");
    na_buf_escaped(w, prod_name(item));
    na_buf_puts(w, "\"]");
    na_buf_puts(w, ",\"base_state\":{");
    na_buf_printf(w, "\"minerals_accumulated\":%d", minerals_before);
    na_buf_printf(w, ",\"mineral_cost_total\":%d", total);
    na_buf_printf(w, ",\"minerals_remaining\":%d", remaining > 0 ? remaining : 0);
    na_buf_printf(w, ",\"mineral_surplus\":%d", surplus);
    na_buf_printf(w, ",\"turns_if_waiting\":%d", turns_if_waiting);
    na_buf_printf(w, ",\"energy_reserves\":%d", credits_before);
    na_buf_printf(w, ",\"pop_size\":%d", (int)base.pop_size);
    na_buf_puts(w, "}");
    na_write_metrics(w, faction_id, base_id);

    /*
    Affordability is part of the action space, not advice. An option the faction cannot pay for
    should not be offered: the engine would refuse it, and offering it invites the brain to
    "decide" something that was never available.
    */
    const bool affordable = affordable_terms;
    na_buf_puts(w, ",\"action_space\":[{\"id\":\"hurry:none\",\"action\":\"Do not hurry\"");
    na_buf_puts(w, ",\"cost\":0,\"cost_unit\":\"credits\"}");
    if (affordable) {
        na_buf_printf(w, ",{\"id\":\"hurry:now\",\"action\":\"Hurry production\",\"cost\":%d", cost);
        na_buf_printf(w, ",\"cost_unit\":\"credits\",\"saves_turns\":%d", turns_if_waiting);
        // Spends credits and completes the item, so it moves two metrics. Both are
        // declared: the orchestrator computes a directive trade-off from `effects`
        // and nothing else, so an undeclared effect is an invisible one.
        //
        // Both are also true *this turn*, which is what earns them the field and what
        // the build options in na_write_action_space cannot claim. energy_reserves is
        // a pool and hurrying draws it down. minerals_remaining is a shortfall and
        // hurrying takes it to exactly zero — which is why the delta is -remaining,
        // the debt itself, and NOT the item's price. Do not "make base.production
        // consistent" by giving its options -cost: that is the na-co2 defect, and the
        // difference is that these two things happen now and a build order does not.
        na_buf_printf(w, ",\"effects\":{\"energy_reserves\":%d,\"minerals_remaining\":%d}}",
                      -cost, -(remaining > 0 ? remaining : 0));
    }
    na_buf_printf(w, "],\"action_space_size\":%d", affordable ? 2 : 1);

    if (native_hurried >= 0) {
        na_buf_printf(w, ",\"native_choice\":\"%s\"", native_hurried ? "hurry:now" : "hurry:none");
    }
}

/*
base.retool — the world view for a production switch that would cost banked minerals.

Observation only, and that is the whole point of the surface as na-lnv found it: the
DETERMINISTIC TIER ALREADY EXISTS. select_build threads a retool category through the whole
production chooser and push_item (build.cpp:840) penalises a category crossing by 400, or 800
with a secret project at risk, gated on check_retool. So this surface never needed a tier built
— it needed a record, and without one coverage cannot see it and na-6db has no baseline to A/B
the brain against even though a baseline is right there.

`previous` and `chosen` are BOTH named because a retool decision is about the pair. The question
is "does the chosen item share the previous item's category", and neither half alone can be
re-derived into it later.

`penalty_applies` is check_retool's own answer rather than our re-derivation of it. Copying the
five conditions here would be a second definition of when minerals are at risk, and a copy that
drifts is how a record starts describing a rule the engine no longer follows.
*/
static void na_build_base_retool(NaBuf* w, int base_id, int prev_id, int chosen) {
    BASE& base = Bases[base_id];
    const int faction_id = base.faction_id;

    na_write_head(w, "base.retool", "base", faction_id);
    na_buf_printf(w, ",\"base_id\":%d", base_id);
    na_buf_puts(w, ",\"base\":\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"");

    /*
    `previous_item`, NOT `current_item` — na_write_base_state already emits a `current_item`
    inside base_state, and it is the queue head. On a retool record those two systematically
    DISAGREE: prev_id is what the base last produced and the queue head is what it is on now,
    and the whole decision is about the pair being different. Two same-named fields that
    disagree by construction is a reader's trap, so the outer one takes the name it earns.
    */
    na_buf_printf(w, ",\"previous_item\":%d", prev_id);
    na_buf_puts(w, ",\"previous_item_name\":\"");
    na_buf_escaped(w, prod_name(prev_id));
    na_buf_puts(w, "\"");
    na_buf_printf(w, ",\"chosen_item\":%d", chosen);
    na_buf_puts(w, ",\"chosen_item_name\":\"");
    na_buf_escaped(w, prod_name(chosen));
    na_buf_puts(w, "\"");

    /*
    The two retool CATEGORIES, from the engine's own mod_base_making. Two items sharing a
    category switch for free; crossing one is what spends the banked minerals. Emitting the
    numbers rather than a derived "would_cost" boolean, for the reason the board fields follow
    too: the threshold is a judgement and the categories are facts.
    */
    const int cat_current = mod_base_making(prev_id, base_id);
    const int cat_chosen = mod_base_making(chosen, base_id);
    na_buf_printf(w, ",\"retool_category_previous\":%d", cat_current);
    na_buf_printf(w, ",\"retool_category_chosen\":%d", cat_chosen);
    na_buf_printf(w, ",\"minerals_accumulated\":%d", base.minerals_accumulated);
    na_buf_printf(w, ",\"retool_exemption\":%d", (int)Rules->retool_exemption);
    na_buf_printf(w, ",\"retool_strictness\":%d", (int)Rules->retool_strictness);
    na_buf_printf(w, ",\"penalty_applies\":%s", na_retool_penalty(base_id) ? "true" : "false");

    // The subject: the decision is ABOUT the item the penalty protects — what a crossing would
    // abandon. Retrieval keys off subjects because neither "continue" nor "cross" is a node in
    // any datalinks, so the action labels alone retrieve nothing (the base.hurry lesson,
    // decision-inputs.md).
    na_buf_puts(w, ",\"subjects\":[\"");
    na_buf_escaped(w, prod_name(prev_id));
    na_buf_puts(w, "\"]");

    na_write_metrics(w, faction_id, base_id);
    na_write_base_state(w, base_id);

    // Two options and no more. The engine's question is binary — keep the category or cross it
    // — and offering the whole build list would describe a different decision.
    na_buf_puts(w, ",\"action_space\":[{\"id\":\"retool:continue\"");
    na_buf_puts(w, ",\"action\":\"Stay in the current retool category\",\"category\":\"retool\"}");
    na_buf_puts(w, ",{\"id\":\"retool:switch\"");
    na_buf_printf(w, ",\"action\":\"Cross retool categories, spending %d banked minerals\"",
                  base.minerals_accumulated);
    na_buf_puts(w, ",\"category\":\"retool\"}],\"action_space_size\":2");

    /*
    The engine's answer, which is the reason this record is worth writing at all — the
    deterministic tier here is not a stub to be replaced but a working baseline (na-lnv), and a
    baseline nobody wrote down cannot be A/B'd against (na-6db).

    Derived from the categories rather than from a flag select_build sets, because select_build
    never decides "switch" as such: it scores the whole build list with the crossing penalty
    applied and the crossing is whether the winner landed outside the current category. That
    comparison IS the engine's answer, not an inference about it.
    */
    na_buf_printf(w, ",\"native_choice\":\"%s\"",
                  cat_current == cat_chosen ? "retool:continue" : "retool:switch");
}

/*
base.workers + base.specialists — the tile-and-citizen allocation, from na-yd4's 27.

TWO REGISTRY IDS, ONE DECISION. mod_base_yield runs a greedy loop that adds the best-scoring
unworked tile until the next one is worth less than a specialist would be, then converts the
leftover population into specialists. There is no separate "how many specialists" step — the
specialist count is what the tile loop did not consume. Emitting two records would double-count
one answer, so this emits one carrying both readings.

NOT A WORLD VIEW, and for a structural reason rather than convenience. The contract's
action_space is pick-one; an allocation over up to 21 tiles is a combinatorial answer that does
not fit that shape, and flattening it into "which tile next" would describe a decision the
engine never makes as a unit. So this is the compact outcome form base.name uses, and neither id
enters OBSERVED — that set is for surfaces where a brain could see and take the decision.

What it records is the RESULT plus the inputs that constrain it, which is what an eval on this
surface would compare: the tile bitmask, the specialist split, and the three yields.
*/
void na_observe_base_yield(int base_id) {
    if (!conf.na.yield_observe || base_id < 0 || base_id >= *BaseCount
    || base_id >= MaxBaseNum) {
        return;
    }
    BASE& base = Bases[base_id];
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_buf_puts(w, "{\"record\":\"base_yield\",\"engine\":\"thinker\"");
    // Both ids, because both are answered here and a reader looking for either should find it.
    na_buf_puts(w, ",\"surface_ids\":[\"base.workers\",\"base.specialists\"]");
    na_buf_printf(w, ",\"turn\":%d,\"faction_id\":%d", *CurrentTurn, (int)base.faction_id);
    na_buf_printf(w, ",\"base_id\":%d", base_id);
    na_buf_puts(w, ",\"base\":\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"");

    na_buf_printf(w, ",\"pop_size\":%d", (int)base.pop_size);
    // The allocation itself: which of the 21 workable tiles are worked, as the engine's own
    // bitmask, plus its population count so a reader need not popcount to sanity-check.
    na_buf_printf(w, ",\"worked_tiles\":%d", (int)base.worked_tiles);
    int worked = 0;
    for (int i = 0; i < 32; i++) {
        if (base.worked_tiles & (1 << i)) {
            worked++;
        }
    }
    na_buf_printf(w, ",\"worked_tile_count\":%d", worked);
    na_buf_printf(w, ",\"specialist_total\":%d", (int)base.specialist_total);
    na_buf_printf(w, ",\"specialist_adjust\":%d", (int)base.specialist_adjust);

    // The three yields the loop was maximising. Reported after base_update, so these are what
    // the allocation produced rather than the running totals it passed through.
    na_buf_printf(w, ",\"nutrient_surplus\":%d", base.nutrient_surplus);
    na_buf_printf(w, ",\"mineral_surplus\":%d", base.mineral_surplus);
    na_buf_printf(w, ",\"energy_surplus\":%d", base.energy_surplus);
    // Whether the allocation had to buy off unrest — the constraint that most often makes it
    // choose a specialist over a good tile.
    na_buf_printf(w, ",\"drone_total\":%d,\"talent_total\":%d",
                  (int)base.drone_total, (int)base.talent_total);
    na_buf_puts(w, "}");
    na_log_record(w);
    na_buf_free(w);
}

/*
base.name — what a new base is called, from na-yd4's 27.

The lowest-stakes surface in the bucket and instrumented last for exactly that reason, under
this bead's own rule. It earns its record on a different axis: WHICH POOL the name came from is
an operational signal nothing else reports.

`mod_name_base` falls through four sources in order — the faction's water list, the faction's
land list, generic two-word combinations, and finally "Sector N". A base called "Sector 41" means
every named pool was exhausted, which is a content problem surfacing as gameplay and is otherwise
invisible. So the record's real payload is `source`, not the name.

NO ACTION SPACE, and that is deliberate rather than an omission. The candidate names come from
files read inside this function; enumerating them would mean re-reading those files on every
base founding to build a list nobody applies. This is an observation of a naming EVENT, and it
takes the compact shape the dialog and divergence records use — no tier, no applied, so nothing
counts it as a decision that was made.
*/
void na_name_base_observed(int faction_id, const char* name, bool sea_base, const char* source) {
    if (!conf.na.name_observe || faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_buf_puts(w, "{\"record\":\"base_name\",\"engine\":\"thinker\"");
    na_buf_printf(w, ",\"surface_id\":\"base.name\"");
    na_buf_printf(w, ",\"turn\":%d,\"faction_id\":%d", *CurrentTurn, faction_id);
    na_buf_puts(w, ",\"name\":\"");
    na_buf_escaped(w, name ? name : "");
    na_buf_puts(w, "\"");
    na_buf_printf(w, ",\"sea_base\":%s", sea_base ? "true" : "false");
    na_buf_printf(w, ",\"source\":\"%s\"", source);
    // The flag that makes this actionable: everything named has run out.
    na_buf_printf(w, ",\"pools_exhausted\":%s",
                  strcmp(source, "sector_fallback") == 0 ? "true" : "false");
    na_buf_puts(w, "}");
    na_log_record(w);
    na_buf_free(w);
}

/*
base.defend_goal — how many defenders a base should hold, from na-yd4's 27.

A RELATIVE decision, and that is the whole character of it. move_upkeep scores every base of a
faction, sorts the scores, and assigns tiers by percentile: top sixteenth is 5, top eighth 4,
top quarter 3, top half 2, the rest 1. So the same base with the same score is a different tier
in a bigger empire, and a record that carried only the tier could not be compared across turns
— which is precisely what na-6db has to do.

Hence `priority_score` and `cohort_size` together. The score is the engine's own value, built
from population, objective status, headquarters, enemies near, recent combat loss and distance
from the front. Emitting the tier alone would be a verdict with its reasoning discarded.
*/
static void na_build_base_defend_goal(NaBuf* w, int base_id, int goal, int score, int cohort) {
    BASE& base = Bases[base_id];
    const int faction_id = base.faction_id;

    na_write_head(w, "base.defend_goal", "base", faction_id);
    na_buf_printf(w, ",\"base_id\":%d", base_id);
    na_buf_puts(w, ",\"base\":\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"");

    na_buf_printf(w, ",\"priority_score\":%d", score);
    na_buf_printf(w, ",\"cohort_size\":%d", cohort);
    // The exposure half of the same question, and the field a board policy already selects on.
    // NOT tiles — plan.cpp weights map_range by region and war state; lower means more exposed.
    na_buf_printf(w, ",\"defend_range\":%d", (int)base.defend_range);

    na_buf_puts(w, ",\"subjects\":[\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"]");

    na_write_metrics(w, faction_id, base_id);
    na_write_base_state(w, base_id);

    // Five tiers, exactly as the engine assigns them. A range rather than a free integer,
    // because anything outside 1..5 is not a goal this engine can act on.
    na_buf_puts(w, ",\"action_space\":[");
    for (int tier = 1; tier <= 5; tier++) {
        na_buf_printf(w, "%s{\"id\":\"defend:%d\",\"action\":\"Hold %d defender%s\"",
                      tier > 1 ? "," : "", tier, tier, tier == 1 ? "" : "s");
        na_buf_puts(w, ",\"category\":\"defend\"}");
    }
    na_buf_puts(w, "],\"action_space_size\":5");

    na_buf_printf(w, ",\"native_choice\":\"defend:%d\"", goal);
    na_buf_printf(w, ",\"native_choice_item\":%d", goal);
}

void na_observe_base_defend_goal(int base_id, int goal, int score, int cohort) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_base_defend_goal(w, base_id, goal, score, cohort);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

/*
faction.tech_steal — which technology to take, from na-yd4's 27.

The action space is NOT the research menu. `na_write_tech_action_space` enumerates what the
faction could *research* (`tech_avail`); what can be *stolen* is what the target holds and we do
not, which is a different set and mostly a disjoint one — a tech we could already research is
usually one we are close enough to that taking it is worth less. Reusing the research writer
here would have offered a plausible list of the wrong options.

`is_steal` separates the two callers: a probe team's deliberate operation, and the acquisition
that comes free with capturing a base. Same chooser, different provenance, and an eval that
could not tell them apart would be comparing an operation against a side effect.
*/
static void na_build_faction_tech_steal(NaBuf* w, int faction_id, int faction_id_tgt,
                                        int tech_id, int is_steal) {
    na_write_head(w, "faction.tech_steal", "turn", faction_id);
    na_buf_printf(w, ",\"target_faction_id\":%d", faction_id_tgt);
    na_buf_puts(w, ",\"target_faction\":\"");
    if (faction_id_tgt > 0 && faction_id_tgt < MaxPlayerNum) {
        na_buf_escaped(w, MFactions[faction_id_tgt].noun_faction);
    }
    na_buf_puts(w, "\"");
    na_buf_printf(w, ",\"acquisition\":\"%s\"", is_steal ? "probe_steal" : "base_capture");

    na_write_metrics(w, faction_id, -1);

    /*
    Every tech the target holds that we do not. `has_tech` on both sides is the engine's own
    test, so this is the real stealable set rather than an approximation of it.
    */
    na_buf_puts(w, ",\"action_space\":[");
    int count = 0;
    for (int id = 0; id < MaxTechnologyNum && count < 64; id++) {
        if (!has_tech(id, faction_id_tgt) || has_tech(id, faction_id)) {
            continue;
        }
        if (count++) {
            na_buf_puts(w, ",");
        }
        na_buf_printf(w, "{\"id\":\"tech:%d\",\"action\":\"", id);
        na_buf_escaped(w, Tech[id].name);
        na_buf_puts(w, "\",\"category\":\"tech\"");
        // The same AI valuation faction.tech emits, so the two tech surfaces can be read
        // against each other rather than in different units.
        na_buf_printf(w, ",\"ai_weights\":{\"growth\":%d,\"tech\":%d,\"wealth\":%d,\"power\":%d}}",
                      Tech[id].AI_growth, Tech[id].AI_tech, Tech[id].AI_wealth, Tech[id].AI_power);
    }
    na_buf_printf(w, "],\"action_space_size\":%d", count);
    na_buf_printf(w, ",\"action_space_truncated\":%s", count >= 64 ? "true" : "false");

    // Techs ARE datalinks nodes, so naming the chosen one makes the grounding hop reachable.
    na_buf_puts(w, ",\"subjects\":[");
    if (tech_id >= 0 && tech_id < MaxTechnologyNum) {
        na_buf_puts(w, "\"");
        na_buf_escaped(w, Tech[tech_id].name);
        na_buf_puts(w, "\"");
    }
    na_buf_puts(w, "]");

    /*
    9999 is the engine's own "nothing to take" sentinel, normalised in steal_tech before this
    is called. Emitted as an explicit id rather than as an absent field, because a missing
    native_choice would be indistinguishable from an adapter that forgot to write one.
    */
    if (tech_id == 9999 || tech_id < 0 || tech_id >= MaxTechnologyNum) {
        na_buf_puts(w, ",\"native_choice\":\"tech:none\"");
    } else {
        na_buf_printf(w, ",\"native_choice\":\"tech:%d\"", tech_id);
        na_buf_puts(w, ",\"native_choice_name\":\"");
        na_buf_escaped(w, Tech[tech_id].name);
        na_buf_puts(w, "\"");
    }
    na_buf_printf(w, ",\"native_choice_item\":%d", tech_id);
}

void na_observe_faction_tech_steal(int faction_id, int faction_id_tgt, int tech_id,
                                   int is_steal) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum
    || faction_id_tgt <= 0 || faction_id_tgt >= MaxPlayerNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_faction_tech_steal(w, faction_id, faction_id_tgt, tech_id, is_steal);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

/*
base.project — which secret project to start, from na-yd4's 27.

The richest action space in the bucket, and the one where a model has most to add: a secret
project is the largest single commitment a base makes, it locks minerals for many turns, and
only one faction on the planet can have each. `find_project` picks by `facility_score` against
the governor weights — a competent local heuristic with no sense of what the rest of the game is
doing.

THE SCORES ARE THE ENGINE'S OWN, from the same `facility_score(item, Wgov)` the chooser uses,
with the same Wgov passed down from the caller. Recomputing them here against locally-guessed
weights would produce a ranking that disagrees with the engine's for reasons no reader could
see — worse than omitting them, because it would carry the engine's authority.

Only genuinely buildable projects are offered: `can_build` is the engine's own availability
test, the same gate the chooser applies. An option the engine would refuse is not an option, and
offering one invites the brain to "decide" something that was never available (the base.hurry
affordability lesson).
*/
static void na_build_base_project(NaBuf* w, int base_id, int chosen, bool declined,
                                  WItem& Wgov) {
    BASE& base = Bases[base_id];
    const int faction_id = base.faction_id;

    na_write_head(w, "base.project", "base", faction_id);
    na_buf_printf(w, ",\"base_id\":%d", base_id);
    na_buf_puts(w, ",\"base\":\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"");
    na_buf_printf(w, ",\"minerals_accumulated\":%d", base.minerals_accumulated);

    na_write_metrics(w, faction_id, base_id);
    na_write_base_state(w, base_id);

    na_buf_puts(w, ",\"action_space\":[{\"id\":\"project:none\"");
    na_buf_puts(w, ",\"action\":\"Start no secret project here\",\"category\":\"project\"}");
    int offered = 1;
    for (int i = SP_ID_First; i <= SP_ID_Last && offered < 32; i++) {
        if (!can_build(base_id, i)) {
            continue;
        }
        na_buf_printf(w, ",{\"id\":\"project:%d\",\"action\":\"", i);
        na_buf_escaped(w, prod_name(-i));
        na_buf_puts(w, "\",\"category\":\"project\"");
        // The engine's own valuation under THIS base's governor weights — the number the
        // chooser actually maximises, not a reconstruction of it.
        na_buf_printf(w, ",\"engine_score\":%d", facility_score((FacilityId)i, Wgov));
        // How many of our own bases are already on it. The chooser caps duplicates; this is
        // the fact behind the cap rather than the cap itself.
        na_buf_printf(w, ",\"already_building\":%d", prod_count(-i, faction_id, base_id));
        na_buf_puts(w, "}");
        offered++;
    }
    na_buf_printf(w, "],\"action_space_size\":%d", offered);
    // Says so when the walk stopped early rather than presenting a truncated list as the whole
    // one — the rule na_audit already follows for its id lists.
    na_buf_printf(w, ",\"action_space_truncated\":%s", offered >= 32 ? "true" : "false");

    /*
    Projects ARE nodes in the datalinks — unlike "continue"/"switch" or "staple" — so naming
    them is what makes the grounding hop reachable at all (decision-inputs.md).
    */
    na_buf_puts(w, ",\"subjects\":[");
    int named = 0;
    for (int i = SP_ID_First; i <= SP_ID_Last && named < 32; i++) {
        if (!can_build(base_id, i)) {
            continue;
        }
        na_buf_printf(w, "%s\"", named ? "," : "");
        na_buf_escaped(w, prod_name(-i));
        na_buf_puts(w, "\"");
        named++;
    }
    na_buf_puts(w, "]");

    if (declined) {
        na_buf_puts(w, ",\"native_choice\":\"project:none\"");
    } else if (chosen < 0) {
        // A negated facility id. Covers the projects themselves and the chooser's two
        // PREREQUISITE answers — Skunkworks and the Subspace Generator — which are named as
        // themselves rather than flattened into a decline, for the reason base.satellite names
        // the aerospace complex.
        na_buf_printf(w, ",\"native_choice\":\"project:%d\"", -chosen);
    } else {
        // find_project can also answer with a MISSILE unit id. Kept distinct: a base told to
        // build a planet buster neither declined a project nor started one.
        na_buf_printf(w, ",\"native_choice\":\"unit:%d\"", chosen);
    }
    na_buf_printf(w, ",\"native_choice_item\":%d", chosen);
    na_buf_puts(w, ",\"native_choice_name\":\"");
    na_buf_escaped(w, prod_name(chosen));
    na_buf_puts(w, "\"");
}

void na_observe_base_project(int base_id, int chosen, bool declined, WItem& Wgov) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_base_project(w, base_id, chosen, declined, Wgov);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

/*
base.satellite — which orbital to build, from na-yd4's 27.

Unusual in this bucket for having a genuinely ENUMERABLE action space. Most surfaces here are
binary or open-ended; the orbital chooser picks among exactly four satellite types, and each
one's availability is decided by engine predicates we can ask directly — has_tech for the
prerequisite, satellite_count against satellite_goal for whether the faction still wants one.
So the record can offer the real options with the real reasons rather than a two-way summary.

`available` is each option's own eligibility, NOT a prediction of what find_satellite will
pick. The chooser also weighs an aerospace-complex prerequisite and a randomised defence bias,
so an option can be available and still not chosen. Conflating the two would produce an action
space that claims to be a ranking.
*/
static void na_build_base_satellite(NaBuf* w, int base_id, int chosen, bool declined) {
    BASE& base = Bases[base_id];
    const int faction_id = base.faction_id;
    static const int kSatellites[] = {
        FAC_ORBITAL_DEFENSE_POD,
        FAC_NESSUS_MINING_STATION,
        FAC_ORBITAL_POWER_TRANS,
        FAC_SKY_HYDRO_LAB,
    };
    const int count = (int)(sizeof(kSatellites) / sizeof(kSatellites[0]));

    na_write_head(w, "base.satellite", "base", faction_id);
    na_buf_printf(w, ",\"base_id\":%d", base_id);
    na_buf_puts(w, ",\"base\":\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"");

    // The prerequisite the whole surface turns on: without orbital access nothing can be
    // launched here, and find_satellite's first answer is to build the complex instead.
    const bool has_complex = has_facility(FAC_AEROSPACE_COMPLEX, base_id)
        || has_project(FAC_SPACE_ELEVATOR, base.faction_id);
    na_buf_printf(w, ",\"has_orbital_access\":%s", has_complex ? "true" : "false");

    na_buf_puts(w, ",\"subjects\":[");
    for (int i = 0; i < count; i++) {
        na_buf_printf(w, "%s\"", i ? "," : "");
        na_buf_escaped(w, prod_name(-kSatellites[i]));
        na_buf_puts(w, "\"");
    }
    na_buf_puts(w, "]");

    na_write_metrics(w, faction_id, base_id);
    na_write_base_state(w, base_id);

    na_buf_puts(w, ",\"action_space\":[{\"id\":\"satellite:none\"");
    na_buf_puts(w, ",\"action\":\"Build no orbital this turn\",\"category\":\"satellite\"}");
    int offered = 1;
    for (int i = 0; i < count; i++) {
        const int item_id = kSatellites[i];
        na_buf_printf(w, ",{\"id\":\"satellite:%d\",\"action\":\"", item_id);
        na_buf_escaped(w, prod_name(-item_id));
        na_buf_puts(w, "\",\"category\":\"satellite\"");
        na_buf_printf(w, ",\"available\":%s",
                      has_tech(Facility[item_id].preq_tech, faction_id) ? "true" : "false");
        // Built-and-queued against the faction's own goal. The engine skips a type once it has
        // enough, so these two numbers are the reason an available option goes unchosen.
        na_buf_printf(w, ",\"built\":%d", satellite_count(faction_id, item_id));
        na_buf_printf(w, ",\"goal\":%d}", satellite_goal(faction_id, item_id));
        offered++;
    }
    na_buf_printf(w, "],\"action_space_size\":%d", offered);

    /*
    `declined` rather than a comparison against GOV_NONE: that sentinel is file-local to
    build.cpp, and repeating its value here would be a second definition of "the chooser
    picked nothing" — the same trap check_retool set on na-lnv.
    */
    if (declined) {
        na_buf_puts(w, ",\"native_choice\":\"satellite:none\"");
    } else if (chosen == -FAC_AEROSPACE_COMPLEX) {
        // The chooser's third answer, and it is neither a satellite nor a decline: build the
        // prerequisite first. Named rather than folded into "none", which would record a base
        // working toward orbit as a base that declined orbit.
        na_buf_puts(w, ",\"native_choice\":\"satellite:aerospace_complex\"");
    } else {
        na_buf_printf(w, ",\"native_choice\":\"satellite:%d\"", -chosen);
    }
    na_buf_printf(w, ",\"native_choice_item\":%d", chosen);
}

void na_observe_base_satellite(int base_id, int chosen, bool declined) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_base_satellite(w, base_id, chosen, declined);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

/*
econ.corner_market — cornering the global energy market, from na-yd4's 27.

The highest-stakes decision in the bucket by some distance: it is a move toward economic
victory, it is AI-only (the whole block is gated on `!is_human`), and it fires at most a
handful of times in a game. decision-inputs.md's rule points straight at it.

The native answer is an affordability-and-timing test, and it is emitted as the three facts it
is made of rather than as its verdict. `cost` in particular is `corner_market()`'s own return,
never re-derived: it scales with the game state and a copy here would be a second opinion about
the price.

Faction scope, so no base_state and metrics with base_id -1.
*/
static void na_build_corner_market(NaBuf* w, int faction_id, int cost, int credits_before,
                                   bool cornered) {
    Faction& plr = Factions[faction_id];

    na_write_head(w, "econ.corner_market", "turn", faction_id);
    na_buf_printf(w, ",\"corner_cost\":%d", cost);
    na_buf_printf(w, ",\"energy_credits_before\":%d", credits_before);
    // Non-zero means a corner is ALREADY running, which is one of the reasons the engine
    // declines. Emitted rather than folded into a boolean so a declined row says which reason.
    na_buf_printf(w, ",\"corner_market_cost_existing\":%d", plr.corner_market_cost);
    na_buf_printf(w, ",\"corner_market_turn\":%d", plr.corner_market_turn);
    na_buf_printf(w, ",\"turns_to_resolve\":%d",
                  (int)Rules->turns_corner_global_energy_market);

    na_write_metrics(w, faction_id, -1);

    na_buf_puts(w, ",\"action_space\":[{\"id\":\"corner:none\"");
    na_buf_puts(w, ",\"action\":\"Do not corner the energy market\"");
    na_buf_puts(w, ",\"cost\":0,\"cost_unit\":\"credits\",\"category\":\"corner\"}");
    na_buf_puts(w, ",{\"id\":\"corner:now\"");
    na_buf_puts(w, ",\"action\":\"Corner the global energy market\"");
    na_buf_printf(w, ",\"cost\":%d,\"cost_unit\":\"credits\",\"category\":\"corner\"", cost);
    // Declared because it happens THIS turn and the orchestrator computes directive trade-offs
    // from `effects` alone. The credits leave the reserve immediately — unlike a build order,
    // which is a commitment paid over turns (the na-co2 distinction).
    na_buf_printf(w, ",\"effects\":{\"energy_reserves\":%d}}]", -cost);
    na_buf_puts(w, ",\"action_space_size\":2");

    na_buf_printf(w, ",\"native_choice\":\"%s\"", cornered ? "corner:now" : "corner:none");
}

void na_observe_corner_market(int faction_id, int cost, int credits_before, bool cornered) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_corner_market(w, faction_id, cost, credits_before, cornered);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

/*
council.call — convening the Planetary Council, from na-yd4's 27.

`call_council` is an engine function that decides internally, so the answer is not a return
value to read. It is observed as a STATE TRANSITION instead: whether STATE_COUNCIL_HAS_CONVENED
was off before the call and on after. That is the engine's answer as an observable fact rather
than an inference about one, which is the same standard base.retool's category comparison meets.

`eligible` comes from the engine's own `can_call_council`, never re-derived — the caller passes
it in for the reason check_retool is passed in rather than copied.
*/
static void na_build_council_call(NaBuf* w, int faction_id, bool eligible, bool called) {
    na_write_head(w, "council.call", "turn", faction_id);
    na_buf_printf(w, ",\"eligible\":%s", eligible ? "true" : "false");
    na_buf_printf(w, ",\"council_has_convened\":%s",
                  (*GameState & STATE_COUNCIL_HAS_CONVENED) ? "true" : "false");

    na_write_metrics(w, faction_id, -1);

    na_buf_puts(w, ",\"action_space\":[{\"id\":\"council:none\"");
    na_buf_puts(w, ",\"action\":\"Do not convene the council\",\"category\":\"council\"}");
    na_buf_puts(w, ",{\"id\":\"council:call\"");
    na_buf_puts(w, ",\"action\":\"Convene the Planetary Council\",\"category\":\"council\"}]");
    na_buf_puts(w, ",\"action_space_size\":2");

    na_buf_printf(w, ",\"native_choice\":\"%s\"", called ? "council:call" : "council:none");
}

void na_observe_council_call(int faction_id, bool eligible, bool called) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_council_call(w, faction_id, eligible, called);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

/*
base.staple — nerve stapling, the first of na-yd4's 27.

Chosen on decision-inputs.md's own rule: low frequency, high stakes. It fires only when a base
is riotous enough and eligible enough for `consider_staple`'s eight-condition gate to open, and
when it does it trades a lasting diplomatic and psych cost for immediate order. That is a
judgement with a long tail, which is where a model's latency can pay for itself.

Invariant 9 holds from the first record, which is what makes this bucket different from the
NO_AI_PATH one: the native path IS the fallback. `consider_staple` already decides; this only
writes down what it decided, so there is nothing to build before a record is safe.

`eligible` is not a field because the record only exists when it is true. Emitting
`"eligible":true` on every row would be a constant dressed as a fact.
*/
static void na_build_base_staple(NaBuf* w, int base_id, bool stapled) {
    BASE& base = Bases[base_id];
    const int faction_id = base.faction_id;

    na_write_head(w, "base.staple", "base", faction_id);
    na_buf_printf(w, ",\"base_id\":%d", base_id);
    na_buf_puts(w, ",\"base\":\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"");

    /*
    The numbers consider_staple's inner test actually weighs, as facts rather than as the
    comparison's result. The threshold is the engine's judgement and can change; the counts are
    what it judged.
    */
    na_buf_printf(w, ",\"drone_total\":%d", (int)base.drone_total);
    na_buf_printf(w, ",\"talent_total\":%d", (int)base.talent_total);
    na_buf_printf(w, ",\"specialist_adjust\":%d", (int)base.specialist_adjust);
    na_buf_printf(w, ",\"nerve_staple_count\":%d", (int)base.nerve_staple_count);
    na_buf_printf(w, ",\"drone_riots_active\":%s",
                  base.drone_riots_active() ? "true" : "false");
    // Who the base was taken from — one of the gate's conditions, and the half of this
    // decision that is not about order.
    na_buf_printf(w, ",\"faction_id_former\":%d", (int)base.faction_id_former);

    // The subject is the base. "Staple" is not a node in any datalinks, so an action label
    // retrieves nothing (the base.hurry lesson, decision-inputs.md).
    na_buf_puts(w, ",\"subjects\":[\"");
    na_buf_escaped(w, base.name);
    na_buf_puts(w, "\"]");

    na_write_metrics(w, faction_id, base_id);
    na_write_base_state(w, base_id);

    na_buf_puts(w, ",\"action_space\":[{\"id\":\"staple:none\"");
    na_buf_puts(w, ",\"action\":\"Leave the drones unstapled\",\"category\":\"staple\"}");
    na_buf_puts(w, ",{\"id\":\"staple:now\"");
    na_buf_puts(w, ",\"action\":\"Nerve staple the base\",\"category\":\"staple\"}]");
    na_buf_puts(w, ",\"action_space_size\":2");

    // The engine's answer, and the reason the record is worth writing at all — na-6db has
    // nothing to A/B against otherwise.
    na_buf_printf(w, ",\"native_choice\":\"%s\"", stapled ? "staple:now" : "staple:none");
}

void na_observe_base_staple(int base_id, bool stapled) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_base_staple(w, base_id, stapled);
    // consider_staple has already acted by the time this runs, so the tier is the engine's.
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

void na_observe_base_retool(int base_id, int prev_id, int chosen) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_base_retool(w, base_id, prev_id, chosen);
    // Always deterministic and always native: the chooser has already answered by the time this
    // is called, and claiming otherwise would put a tier on the record the brain never held.
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

void na_observe_base_hurry(int base_id, int item, int minerals_before, int credits_before,
                           int native_hurried) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_build_base_hurry(w, base_id, item, minerals_before, credits_before,
                        native_hurried ? 1 : 0);
    na_buf_puts(w, ",\"tier\":\"deterministic\",\"applied\":\"native\"}");
    na_log_record(w);
    na_buf_free(w);
}

/*
base.hurry, decided rather than observed.

The strictest of the four, because it is the one that can lose something irreversibly, and the
only one where deciding meant moving the hook rather than assigning a return value.
mod_base_hurry both decides AND spends on its way out through hurry_item, so there is no point
after it at which a different answer can still be given. This runs first instead, and calls the
deterministic tier only when it is standing down.

Three engine checks before any purchase, all the engine's own: can_hurry_item, a positive
hurry_cost, and enough reserves to pay it. hurry_item does the credit debit and the mineral
credit together — doing either half here would be how a faction gets free production.

Returns what the engine hook should return: 1 hurried, 0 did not.

Exactly one record on every path, which is why this owns the fallback rather than letting the
caller handle it. Falling back means running mod_base_hurry and reporting what IT did, and a
caller that wrote its own record for that case would either duplicate this one or build the
world view twice to avoid it.

"hurry:none" is a real decision, not an absence. A brain that judges the credits better kept is
answering the question, and the deterministic tier is deliberately NOT consulted afterwards —
asking it to second-guess a considered "no" would make the surface unfalsifiable.
*/
int na_decide_base_hurry(int base_id, int item, int minerals_before, int credits_before) {
    if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
        return mod_base_hurry();
    }
    BASE& base = Bases[base_id];
    Faction& plr = Factions[base.faction_id];

    NaBuf w;
    na_buf_init(&w);
    na_build_base_hurry(&w, base_id, item, minerals_before, credits_before, -1);

    int rc = 0;
    bool decided = false;
    const char* tier = "deterministic";
    const char* how = "native";
    const char* chosen = "hurry:none";
    int spent = 0;
    char detail[192];
    detail[0] = '\0';

    if (w.failed) {
        snprintf(detail, sizeof(detail), "world view could not be built");
    } else {
        na_write_decision_deadline(&w);  // before the close, so it is in the body AND the record
        const size_t open_len = w.len;
        na_buf_puts(&w, "}");
        NaBuf body;
        if (!w.failed && na_http_post(llm_endpoint.c_str(), "/decide", w.data,
                                      conf.na.llm_timeout_ms, &body)) {
            char action_id[64];
            if (!na_json_string(body.data, "action_id", action_id, sizeof(action_id))) {
                snprintf(detail, sizeof(detail), "no action_id in reply");
            } else if (na_action_is_defer(action_id)) {
                /*
                Deferred, not failed. `applied` and `how` are left exactly as the deterministic
                tier set them — the engine's own pick, applied now, because the game cannot wait —
                and `detail` is left EMPTY so no fallback_reason is written. Only the tier moves.
                */
                tier = "deferred";
                // `decided` stays false, so mod_base_hurry() below decides and spends exactly as
                // it would have. The record then reports what the deterministic tier did, under
                // the deferred tier — which is the truth on both counts.
            } else if (strcmp(action_id, "hurry:none") == 0) {
                decided = true;
                rc = 0;
                tier = "llm";
                how = na_json_true(body.data, "degraded") ? "llm_degraded" : "llm";
            } else if (strcmp(action_id, "hurry:now") != 0) {
                snprintf(detail, sizeof(detail), "unparseable action_id %.48s", action_id);
            } else {
                int remaining = 0;
                int cost = 0;
                // Same derivation the action space used, because it is the same function —
                // an option offered and then refused on a re-derived number would be a
                // divergence invented by us rather than one the engine caused.
                if (!na_hurry_terms(base_id, item, base.minerals_accumulated,
                                    plr.energy_credits, NULL, &remaining, &cost)) {
                    snprintf(detail, sizeof(detail),
                             "cannot hurry: cost=%d reserves=%d remaining=%d",
                             cost, plr.energy_credits, remaining);
                } else {
                    hurry_item(base_id, remaining, cost);
                    decided = true;
                    rc = 1;
                    spent = cost;
                    chosen = "hurry:now";
                    tier = "llm";
                    how = na_json_true(body.data, "degraded") ? "llm_degraded" : "llm";
                }
            }
            na_buf_free(&body);
        } else {
            snprintf(detail, sizeof(detail), "orchestrator unreachable or slow");
        }
        if (!w.failed) {
            w.len = open_len;
            w.data[w.len] = '\0';
        }
    }

    if (!decided) {
        // Standing down: the deterministic tier decides and spends, and the record reports
        // what it did rather than what was asked for.
        rc = mod_base_hurry();
        chosen = rc ? "hurry:now" : "hurry:none";
        spent = rc ? credits_before - plr.energy_credits : 0;
    }

    na_buf_printf(&w, ",\"tier\":\"%s\",\"applied\":\"%s\"", tier, how);
    na_buf_printf(&w, ",\"applied_item\":\"%s\"", chosen);
    na_buf_printf(&w, ",\"credits_spent\":%d", spent);
    na_buf_printf(&w, ",\"energy_reserves\":%d", plr.energy_credits);
    if (detail[0]) {
        na_buf_puts(&w, ",\"fallback_reason\":\"");
        na_buf_escaped(&w, detail);
        na_buf_puts(&w, "\"");
    }
    na_buf_puts(&w, "}");
    na_log_record(&w);
    na_buf_free(&w);
    return rc;
}

/*
The action-space audit: does every option we offer survive the path a real answer takes?

An offered id goes emitter -> string -> parser -> apply gate. Each audit below walks that whole
path for every option on a surface, rather than asking one predicate about itself.

Mismatches are listed, not just counted, and the list is capped — an audit that printed four
hundred broken ids would be as unreadable as one that printed none. When the cap bites it says
so in the record, because a truncated list that looks complete is worse than an obvious one.
*/
static const int NA_AUDIT_LIST_CAP = 12;

struct NaAudit {
    int offered;
    int rejected;      // offered, but the gate that applies it would refuse
    int hidden;        // the gate would accept it, but it was never offered
};

static void na_audit_open(NaBuf* w, const char* surface_id, int faction_id) {
    na_buf_printf(w, "{\"surface_id\":\"%s\",\"engine\":\"thinker\"", surface_id);
    na_buf_printf(w, ",\"event\":\"audit\",\"turn\":%d,\"faction_id\":%d", *CurrentTurn, faction_id);
}

static void na_audit_close(NaBuf* w, const NaAudit* a) {
    na_buf_printf(w, ",\"offered\":%d,\"rejected\":%d,\"hidden\":%d}",
                  a->offered, a->rejected, a->hidden);
    na_log_record(w);
}

/*
base.production. The predicates match by construction, so what this really exercises is the id
encoding — in particular the facility negation, where the emitter writes a positive id and the
parser stores it negated. A sign error there offers the brain an id that parses to a different
item entirely, and every predicate on both sides would still agree.
*/
static int na_audit_base_production(int base_id) {
    BASE& base = Bases[base_id];
    const int faction_id = base.faction_id;
    NaAudit a = {0, 0, 0};
    NaBuf w;
    na_buf_init(&w);
    na_audit_open(&w, "base.production", faction_id);
    na_buf_printf(&w, ",\"base_id\":%d", base_id);
    na_buf_puts(&w, ",\"rejected_ids\":[");
    int listed = 0;

    for (int pass = 0; pass < 2; pass++) {
        const int last = pass == 0 ? MaxProtoNum - 1 : SP_ID_Last;
        for (int id = pass == 0 ? 0 : 1; id <= last; id++) {
            const bool offered = pass == 0
                ? (veh_avail(id, faction_id, base_id) && can_build_unit(base_id, id))
                : (facility_avail((FacilityId)id, faction_id, base_id, 0)
                   && can_build(base_id, id));
            char action_id[64];
            snprintf(action_id, sizeof(action_id), pass == 0 ? "unit:%d" : "facility:%d", id);
            int item = 0;
            const bool parses = na_parse_item_id(action_id, &item);
            const bool accepted = parses && na_item_is_legal(base_id, item);

            if (offered) {
                a.offered++;
                if (!accepted) {
                    a.rejected++;
                    if (listed < NA_AUDIT_LIST_CAP) {
                        if (listed++) { na_buf_puts(&w, ","); }
                        na_buf_printf(&w, "\"%s\"", action_id);
                    }
                }
            } else if (accepted) {
                a.hidden++;
            }
        }
    }
    na_buf_puts(&w, "]");
    if (a.rejected > listed) {
        na_buf_printf(&w, ",\"rejected_ids_truncated\":%d", a.rejected - listed);
    }
    na_audit_close(&w, &a);
    na_buf_free(&w);
    return a.rejected + a.hidden;
}

static int na_audit_faction_tech(int faction_id) {
    NaAudit a = {0, 0, 0};
    NaBuf w;
    na_buf_init(&w);
    na_audit_open(&w, "faction.tech", faction_id);
    na_buf_puts(&w, ",\"rejected_ids\":[");
    int listed = 0;

    for (int id = 0; id < MaxTechnologyNum; id++) {
        const bool offered = tech_avail(id, faction_id);
        char action_id[64];
        snprintf(action_id, sizeof(action_id), "tech:%d", id);
        int tech_id = 0;
        const bool accepted = na_parse_tech_id(action_id, &tech_id)
                              && na_tech_is_legal(faction_id, tech_id);
        if (offered) {
            a.offered++;
            if (!accepted) {
                a.rejected++;
                if (listed < NA_AUDIT_LIST_CAP) {
                    if (listed++) { na_buf_puts(&w, ","); }
                    na_buf_printf(&w, "\"%s\"", action_id);
                }
            }
        } else if (accepted) {
            a.hidden++;
        }
    }
    na_buf_puts(&w, "]");
    if (a.rejected > listed) {
        na_buf_printf(&w, ",\"rejected_ids_truncated\":%d", a.rejected - listed);
    }
    na_audit_close(&w, &a);
    na_buf_free(&w);
    return a.rejected + a.hidden;
}

/*
faction.se — the audit that can actually find something.

The action space and the apply gate reason about legality differently here, and the difference
is not a refactor away: the action space filters on the model in force, the prerequisite tech
and the faction's forbidden value, while society_avail is the engine's own answer to the same
question. Any disagreement is a real defect in one of them, and which one is not obvious from
here — so both directions are reported separately rather than summed.
*/
static int na_audit_faction_se(int faction_id) {
    const int* current = &Factions[faction_id].SE_Politics;
    NaAudit a = {0, 0, 0};
    NaBuf w;
    na_buf_init(&w);
    na_audit_open(&w, "faction.se", faction_id);
    na_buf_puts(&w, ",\"rejected_ids\":[");
    int listed = 0;
    int hidden_listed = 0;
    char hidden_ids[512];
    hidden_ids[0] = '\0';

    for (int f = 0; f < MaxSocialCatNum; f++) {
        for (int m = 0; m < MaxSocialModelNum; m++) {
            // The action space's own three exclusions, in the order na_build_faction_se applies
            // them. Kept literal rather than factored out: the point is to compare what that
            // emitter actually does against the engine, and a shared helper would make the two
            // agree by construction and test nothing.
            const int preq = SocialField[f].soc_preq_tech[m];
            const bool offered =
                m != current[f]
                && (preq < 0 || has_tech(preq, faction_id))
                && !(MFactions[faction_id].soc_opposition_category == f
                     && MFactions[faction_id].soc_opposition_model == m);

            char action_id[64];
            snprintf(action_id, sizeof(action_id), "se:%d:%d", f, m);
            int pf = -1;
            int pm = -1;
            const bool accepted = na_parse_se_id(action_id, &pf, &pm)
                                  && society_avail(pf, pm, faction_id);

            if (offered) {
                a.offered++;
                if (!accepted) {
                    a.rejected++;
                    if (listed < NA_AUDIT_LIST_CAP) {
                        if (listed++) { na_buf_puts(&w, ","); }
                        na_buf_printf(&w, "\"%s\"", action_id);
                    }
                }
            } else if (accepted) {
                a.hidden++;
                if (hidden_listed < NA_AUDIT_LIST_CAP) {
                    const size_t used = strlen(hidden_ids);
                    snprintf(hidden_ids + used, sizeof(hidden_ids) - used, "%s\"%s\"",
                             hidden_listed ? "," : "", action_id);
                    hidden_listed++;
                }
            }
        }
    }
    na_buf_puts(&w, "]");
    if (a.rejected > listed) {
        na_buf_printf(&w, ",\"rejected_ids_truncated\":%d", a.rejected - listed);
    }
    // Reported separately from `rejected`: an offered option the engine refuses is an illegal
    // move waiting to happen, a legal option never offered is a choice the brain cannot make.
    // Same count, opposite defects.
    na_buf_printf(&w, ",\"hidden_ids\":[%s]", hidden_ids);
    if (a.hidden > hidden_listed) {
        na_buf_printf(&w, ",\"hidden_ids_truncated\":%d", a.hidden - hidden_listed);
    }
    na_audit_close(&w, &a);
    na_buf_free(&w);
    return a.rejected + a.hidden;
}


int na_audit(int faction_id) {
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return 0;
    }
    int bad = 0;
    bad += na_audit_faction_tech(faction_id);
    bad += na_audit_faction_se(faction_id);
    for (int i = 0; i < *BaseCount && i < MaxBaseNum; i++) {
        if (Bases[i].faction_id != faction_id) {
            continue;
        }
        bad += na_audit_base_production(i);
        // base.hurry is deliberately absent. Its action space and its apply gate now call one
        // function (na_hurry_terms), so they cannot disagree and a check would be a check that
        // can never fail — which reads as coverage while testing nothing. The surfaces audited
        // here are the ones where two pieces of code independently decide what is legal.
    }
    return bad;
}

/*
Startup screen button positions as fractions of the client area, measured at 2560x1440.
Fractions rather than pixels so a different window size does not silently click empty
space. QUICK START was the fourth of seven right-aligned buttons.

FALLBACK ONLY since na-nnn. A screen fraction identifies a menu ITEM only for as long as
the menu keeps the shape it was measured against, and it does not announce when it stops:
the click still lands, on whatever has moved under it. v5.5 replaced the engine's menu with
our own #TOPMENU (modmenu.txt), bottom-anchored at eight items where the engine drew seven,
so every entry moved up one row and this coordinate began selecting SCENARIO — which opens
a file browser, produces no session, and reads in the log as "no session after quickstart".
Photographed at 2560x1440 while diagnosing it.

na_autoload_menu_choice() below is the real path now: top_menu is our code, so the autoload
names the item it wants instead of aiming at where the item used to be drawn. These stay for
a menu we did not build (an older DLL, a hand-edited modmenu.txt), where aiming is all there
is.
*/
static const double NA_QUICKSTART_FX = 2370.0 / 2560.0;
static const double NA_QUICKSTART_FY = 1034.0 / 1440.0;

static void na_post_click_frac(HWND hwnd, double fx, double fy) {
    RECT rc;
    if (!hwnd || !GetClientRect(hwnd, &rc)) {
        return;
    }
    int x = (int)((rc.right - rc.left) * fx);
    int y = (int)((rc.bottom - rc.top) * fy);
    LPARAM pos = MAKELPARAM(x, y);
    PostMessageA(hwnd, WM_MOUSEMOVE, 0, pos);
    PostMessageA(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pos);
    PostMessageA(hwnd, WM_LBUTTONUP, 0, pos);
}

static void na_autoload_log(const char* event, const char* detail, int ok) {
    FILE* fp = na_log_open();
    if (!fp) {
        return;
    }
    fprintf(fp, "{\"surface_id\":\"na.autoload\",\"engine\":\"thinker\",\"event\":\"%s\"", event);
    fputs(",\"detail\":\"", fp);
    na_write_escaped(fp, detail);
    fprintf(fp, "\",\"halted\":%d,\"turn\":%d,\"ok\":%s}\n",
            *GameHalted, *CurrentTurn, ok ? "true" : "false");
    fflush(fp);
}

enum NaAutoState {
    NA_AS_WAIT_STARTUP = 0,
    NA_AS_WAIT_PLANETFALL,
    NA_AS_WAIT_SESSION,
    NA_AS_DONE,
};

/*
Hoisted out of na_autoload_tick so na_auto_turn_tick can ask whether the autoload
sequence has finished. The two run from the same window procedure and both act on
a live session, so "has the other one stopped?" has to be answerable — otherwise
auto-turn can end a turn in the wasted QUICK START game during the seconds
between the session going live and the savegame replacing it, which would look
exactly like the harness working while the run it produced was of the wrong game.
*/
static int na_autoload_state = NA_AS_WAIT_STARTUP;

/*
Set once top_menu has answered the main menu on the autoload's behalf, so na_autoload_tick
knows not to also click at NA_QUICKSTART_F*. Both would be wrong: the click would land in a
session that had already started.
*/
static bool na_autoload_menu_taken = false;

/*
The menu item -na-autoload wants, or -1 for "nobody is asking, show the menu".

Called by top_menu instead of aiming a synthetic click at a pixel. The autoload's whole job
at the main menu is to pick QUICK START, and since v5.5 the code drawing that menu is ours —
so it can be told which item, rather than made to guess where the item is. That removes the
class of failure na-nnn was: a coordinate measured against one menu layout, still clicking
confidently after the layout changed underneath it.

Index 1 is QUICK START in #TOPMENU (modmenu.txt), and top_menu's own switch reads it the same
way: `case 0: case 1: map_menu(menu_choice == 1)`. The two agree because they read the same
list; nothing here depends on where it is drawn, or at what resolution.

Answers exactly once. A second call returns -1, so returning to the menu — the quickstart
having failed, or the player quitting to it — shows the human the menu rather than silently
starting another game.
*/
int na_autoload_menu_choice() {
    // -na-new-game answers the same menu with the same item, and that is the whole of the
    // new-game path (na-px5): QUICK START already runs faction, map and difficulty setup with
    // no dialogs, so a seeded start is that path plus a stated seed. Nothing new to drive.
    const bool want_new_game = na_new_game_requested();
    if ((na_autoload.empty() && !want_new_game) || na_autoload_menu_taken) {
        return -1;
    }
    na_autoload_menu_taken = true;
    na_autoload_log("menu_choice",
                    want_new_game ? "QUICK START for -na-new-game (#TOPMENU index 1)"
                                  : "QUICK START (#TOPMENU index 1)",
                    1);
    return 1;
}

/*
Whether this launch was asked to start a new seeded game (na-px5).

A function rather than a bare `na_new_game_seed != 0` at each call site, because the two things
a caller wants to know are different: *was a new game requested* and *what seed*. Reading the
variable for the first question is how a seed of 0 — which is indistinguishable from "no flag"
— becomes a bug spread across every site that checks it.

Seed 0 cannot be requested. That is a real limitation, stated here rather than discovered: the
sentinel and the value share a variable, and 1 is as good a first seed as 0.
*/
bool na_new_game_requested() {
    return na_new_game_seed != 0;
}

/*
The seed the engine should use, or 0 to leave it alone. Called from game_init.
*/
int na_new_game_map_seed() {
    return na_new_game_seed;
}

/*
Ocean coverage for a seeded map, 0 (most land) to 2 (most ocean). Default 1 — balanced.

A constant rather than a draw, because a seeded ladder needs seeds to vary the terrain and not
its viability (na-ywn). -na-map-ocean overrides it for anyone deliberately testing a water world.
*/
int na_new_game_ocean() {
    return na_new_game_ocean_value;
}

/*
True once -na-autoload has finished, either by loading or by giving up, and
trivially true when no autoload was asked for.
*/
bool na_autoload_settled() {
    return na_autoload.empty() || na_autoload_state == NA_AS_DONE;
}

void na_autoload_tick() {
    int& state = na_autoload_state;
    static DWORD first_tick = 0;
    static DWORD state_since = 0;
    static bool announced = false;

    if (state == NA_AS_DONE) {
        return;
    }

    if (!announced) {
        announced = true;
        na_autoload_log("hook_alive", na_autoload.c_str(), 1);
    }
    /*
    -na-new-game drives the same menu path as -na-autoload (QUICK START, then the PLANETFALL
    intro), only without a save to load at the end. Leaving here on an empty na_autoload alone
    meant a new-game run never confirmed PLANETFALL: under Xvfb nobody presses its OK, so the
    run sat at turn 0 with GameHalted set until the harness timeout (aegis-5af).
    */
    const bool new_game = na_new_game_requested();
    if (na_autoload.empty() && !new_game) {
        state = NA_AS_DONE;
        return;
    }

    DWORD now = GetTickCount();
    if (first_tick == 0) {
        first_tick = now;
        state_since = now;
    }
    DWORD in_state = now - state_since;

    switch (state) {
    case NA_AS_WAIT_STARTUP:
        /*
        Two ways past the main menu, and the first one skips the wait entirely.

        If top_menu already answered for us (na_autoload_menu_choice), there is nothing to
        click and nothing to wait for — the quickstart is under way, and clicking now would
        put a stray press into a starting session. Note this must be checked BEFORE the
        GameHalted guard below: a quickstart that reaches a session quickly clears
        GameHalted, and a guard waiting for it to be SET would then hold this state forever,
        which is a hang rather than the give-up it would resemble.
        */
        if (na_autoload_menu_taken) {
            na_autoload_log("quickstart_selected", "top_menu answered directly", 1);
            state = NA_AS_WAIT_PLANETFALL;
            state_since = now;
            return;
        }
        /*
        Wait for the engine to FINISH starting, not merely to have started. Firing early
        produced a perfect log and a main menu, because the engine's own startup drew
        over everything we had just done - indistinguishable from doing nothing.
        */
        if (in_state < 12000 || !*GameHalted) {
            return;
        }
        na_post_click_frac(na_input_hwnd, NA_QUICKSTART_FX, NA_QUICKSTART_FY);
        na_autoload_log("click_quickstart", "", 1);
        state = NA_AS_WAIT_PLANETFALL;
        state_since = now;
        return;

    case NA_AS_WAIT_PLANETFALL:
        // Give the intro dialog time to appear, then confirm it.
        if (in_state < 8000) {
            return;
        }
        if (na_input_hwnd) {
            PostMessageA(na_input_hwnd, WM_KEYDOWN, VK_RETURN, 0);
            PostMessageA(na_input_hwnd, WM_KEYUP, VK_RETURN, 0);
        }
        na_autoload_log("confirm_planetfall", "VK_RETURN", 1);
        state = NA_AS_WAIT_SESSION;
        state_since = now;
        return;

    case NA_AS_WAIT_SESSION: {
        // GameHalted clearing is the real signal that a session exists.
        if (*GameHalted) {
            if (in_state > 40000) {
                na_autoload_log("give_up", "no session after quickstart", 0);
                state = NA_AS_DONE;
            }
            return;
        }
        if (na_autoload.empty()) {
            // -na-new-game: the generated game IS the session; there is nothing to load.
            na_autoload_log("new_game_session", "PLANETFALL confirmed, session running", 1);
            state = NA_AS_DONE;
            return;
        }
        char path[1024] = {};
        snprintf(path, sizeof(path), "%s", na_autoload.c_str());
        // flag 0 and the 0x5FD120 call, matching the engine's replay path exactly.
        int status = mod_load_daemon(path, 0);
        if (status == SAVE_LOAD_VALID) {
            na_post_load();
            *GameHalted = 0;
        }
        char detail[128];
        snprintf(detail, sizeof(detail), "%s status=%d", path, status);
        na_autoload_log("loaded", detail, status == SAVE_LOAD_VALID);
        state = NA_AS_DONE;
        return;
    }
    default:
        state = NA_AS_DONE;
        return;
    }
}

/*
=============================================================================
Unattended runs: the two ways a run never ends by itself
=============================================================================

Under Xvfb both of them present as the same symptom — a live process, drawing
nothing anybody can see, producing no new log lines — and neither is a crash, so
a harness that only watches for exit codes waits forever.

  1. Nothing tells the game to stop. terranx.exe plays until somebody quits it,
     and there is no somebody.
  2. A modal MessageBoxA blocks on an OK that no one is there to click. That is a
     process hung forever, not a failed run (docs/headless-harness.md §3.3).

Both are answered below, both behind the same predicate, and the predicate is
false for every ordinary session — an interactive run reaches none of this code
beyond one comparison.
*/

/*
Is anybody driving?

Reads the raw command line rather than consulting `na_autoload`, which is what
the obvious implementation would do, and the reason is a sequencing detail that
is easy to miss: FOUR of the message boxes that need gating fire from DllMain
BEFORE cmd_parse has run at all. The debug.txt, thinker.ini and thinker_user.ini
failures, and exit_fail() reached from patch_setup, all precede or sit inside the
`!cmd_parse(&conf) || !patch_setup(&conf)` line in main.cpp. At that moment
na_autoload is still an empty string, so a gate that consulted it would report
"interactive" for precisely the earliest dialogs — the ones that fire before a
window exists, which are the worst ones to hang on because there is nothing on
screen to explain the hang.

Once the command line is being read anyway, an explicit `-na-headless` token
costs no more than inferring one and says what it means. It is not the only
signal: `-na-autoload` is on its own conclusive, because it exists to replace the
human who would otherwise be clicking through the main menu, and requiring a
second flag to restate that would mean one forgotten flag silently reinstates the
hang this code exists to remove.

`-na-exit-turn` is deliberately NOT in the set, though it is the third flag of
the same family. It bounds a run's LENGTH, which an attended session can
reasonably want while still wanting to see an error dialog; it is not evidence
that the seat is empty. Suppression should follow from "nobody is here", never
from "this run is finite".

This deliberately only asks WHETHER a token is present and never parses a value.
The values belong to cmd_parse; a second parser that read them would be a second
parser that could disagree with the first, and the disagreement would show up as
a run that autoloads but does not suppress, or the reverse.

Computed once — a process's command line does not change, and this is consulted
from paths where being cheap is part of being safe.
*/
bool na_headless() {
    static int cached = -1;
    if (cached >= 0) {
        return cached != 0;
    }
    cached = 0;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return false;
    }
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"-na-headless") || !wcscmp(argv[i], L"-na-autoload")) {
            cached = 1;
            break;
        }
    }
    LocalFree(argv);
    return cached != 0;
}

/*
Record a dialog that was never shown.

Written into the observation log as well as stderr, because stderr is not a
channel we can rely on here: terranx.exe is a GUI-subsystem binary, so whether
its stderr reaches the terminal depends on how Wine was invoked, and the earliest
of these fires from DllMain before any harness has attached to anything. The
JSONL file is on disk, flushed per line, and is already the artifact the run is
collecting — so the authoritative account of a suppressed dialog ends up sitting
next to the records of the turns that led to it, which is where somebody reading
the run backwards will look. stderr is written too, because when it does work it
is the first thing a human watching the run sees.

No game state is stamped on these records, unlike na_autoload_log which reports
*GameHalted and *CurrentTurn. Three of the callers run before the engine has
initialised those globals, so the values would be whatever the mapped image
happened to contain — a number that reads as a measurement and is not one.
*/
static void na_dialog_log(const char* event, const char* text, const char* caption, UINT type) {
    FILE* fp = na_log_open();
    if (fp) {
        fprintf(fp, "{\"surface_id\":\"na.headless\",\"engine\":\"thinker\",\"event\":\"%s\"", event);
        fputs(",\"text\":\"", fp);
        na_write_escaped(fp, text ? text : "");
        fputs("\",\"caption\":\"", fp);
        na_write_escaped(fp, caption ? caption : "");
        fprintf(fp, "\",\"mb_type\":%u}\n", (unsigned)type);
        fflush(fp);
    }
    fprintf(stderr, "[thinker] %s: %s\n", caption ? caption : MOD_VERSION, text ? text : "");
    fflush(stderr);
}

/*
MessageBoxA for a run that may have nobody watching it.

A drop-in replacement, and drop-in is the entire design. The alternative — an
`na_fatal()` helper called from the fatal sites only — would force THIS function
to hold an opinion about which sites are fatal, and that judgement already exists
at every call site, encoded in whether the next statement is exit_fail(). Two
copies of one judgement is how the copies drift, and the drift would be silent:
somebody adds a message box, forgets to classify it here, and a fatal error is
either suppressed-and-continued or a warning kills the run.

So this function decides nothing about severity. It suppresses the *rendering*
and returns; the caller's own next statement still decides whether the process
dies. That gets AGENTS.md invariant 7's posture for free — a fatal site still
calls exit_fail() immediately afterwards, so a suppressed fatal error terminates.
It is never swallowed and carried past, which would be strictly worse than the
hang it replaced: a hung run produces no data, whereas a run continuing from a
knowingly broken engine produces data that looks exactly like the good kind.

The one real judgement here is MB_TYPEMASK, and it is a narrow one. An MB_OK box
offers exactly one answer, so returning IDOK is not a decision taken on the
operator's behalf — it is the only thing OK could ever have meant. Anything else
(MB_YESNO and relatives) is a question whose answer changes what the game does,
and silently picking one would be exactly the blanket suppression invariant 7
forbids. There is no correct silent answer, so we decline to invent one and stop
the run, with the question itself in the log so it can be settled in
configuration and the run repeated. The asymmetry is what makes that the right
way round: refusing costs one run, guessing costs the credibility of every run
that does not visibly fail.

An interactive session never reaches any of that — na_headless() is false and
this is a forwarding call with the original arguments.
*/
int na_message_box(HWND hwnd, const char* text, const char* caption, UINT type) {
    if (!na_headless()) {
        return MessageBoxA(hwnd, text, caption, type);
    }
    if ((type & MB_TYPEMASK) == MB_OK) {
        na_dialog_log("dialog_suppressed", text, caption, type);
        return IDOK;
    }
    na_dialog_log("dialog_unanswerable", text, caption, type);
    na_log_close();
    exit(NA_EXIT_UNANSWERABLE);
}

/*
End the process once -na-exit-turn turns have been played.

WHERE this is called from is the whole of the design, so it is worth stating
plainly: the first statement of mod_turn_upkeep (game.cpp), before that function
advances the turn counter.

mod_turn_upkeep is the engine's between-turns seam — hooked into control_turn and
net_control_turn (patch.cpp:669-670), and the place *CurrentTurn is incremented
(game.cpp, `*CurrentMissionYear = game_year(++(*CurrentTurn))`). So on entry
*CurrentTurn still names the turn that has just FINISHED: every faction's upkeep
for it has run, every decision hook has fired and flushed its record, and the
turn's autosave has been written (mod_faction_upkeep calls auto_save() for the
map owner). Exiting here ends the run on a turn boundary holding a complete set
of artifacts for exactly N turns — which is the property that makes two runs of
the same save comparable, and the reason a truncated final turn would be worse
than useless rather than merely short.

The sites that look more natural are each wrong for their own reason:

  - mod_auto_save (savegame.cpp) is the tempting one, since it is already the
    per-turn artifact hook. But it is gated on autosave_interval, on RULES_IRONMAN
    and on PBEM, so an exit hung off it would silently never fire for a run
    configured any of three perfectly ordinary ways. A flag that is present and
    inert is worse than a missing flag, because it reads as coverage.
  - The tail of mod_faction_upkeep runs once PER FACTION. Exiting from there would
    stop partway through the remaining factions and leave the final turn in the
    log half-populated — and a half-populated turn is not a shorter run, it is a
    turn that looks complete and is not.
  - The window procedure, where na_autoload_tick already lives, is re-entered from
    the ModPeekMessage idle hook while the engine is mid-computation. It can be
    reached at any instant inside a turn, including between an observation record
    being built and being committed.

Zero and negative limits mean "no limit", so the flag is absent by default and an
operator cannot end a run before it starts by fat-fingering the value.
*/
/*
End our own turn when nothing else is going to.

The gap this closes: -na-autoload reaches a live session and then the run stops
dead, because a loaded save resumes at the PLAYER's turn and the engine waits for
the player. mod_turn_upkeep is only reached by ending a turn, so without this
na_exit_turn_check never runs either, and -na-exit-turn cannot terminate the run
it was passed to. Measured 2026-08-01 before this existed: a headless session sat
at turn 44 for seven minutes and produced no autosave, no decision record and no
exit record. It looked like a hang and was in fact a game politely waiting.

WHY A STALL TIMER. The condition is "the turn number has not changed in N
seconds", not "N seconds have passed". The engine legitimately spends a long time
not accepting input — the other factions' turns, combat animations, the council.
A periodic timer would fire into all of that; a stall timer re-arms every time
*CurrentTurn moves, so it only ever speaks when the game has genuinely settled and
the thing it settled on is us.

WHY Console_end_my_turn AND NOT A KEYSTROKE. headless-harness.md §3.0.2 measured
that the in-game map UI reads the mouse through DirectInput and ignores posted
window messages, so the trick that works on the startup screen does not work here.
This is the same move -na-autoload makes with mod_load_daemon: call the engine's
own function rather than synthesise the input a human would have used.

THE KNOWN HAZARD, AND WHY THIS IS STILL THE RIGHT SHAPE. §3.0.2 also measured that
a modal dialog freezes every thread we have, so if ending a turn raises one — "you
have units with moves remaining" is the obvious candidate — nothing of ours runs
again and the run hangs. That is precisely why NA_TIMEOUT exists at the harness
layer and why this logs immediately BEFORE the call rather than after: if the call
never returns, the last line in the log is the attempt, which is the difference
between diagnosing this in a minute and bisecting it. Do not move that write.
*/
void na_auto_turn_tick() {
    static int last_turn = -1;
    static DWORD since = 0;
    static bool in_call = false;

    if (na_auto_turn <= 0 || in_call) {
        return;
    }
    // No session, or the autoload sequence still owns the game. Reset rather than
    // accumulate: time spent at the main menu is not the turn failing to advance.
    if (*GameHalted || !na_autoload_settled() || !MapWin) {
        last_turn = -1;
        return;
    }
    DWORD now = GetTickCount();
    if (*CurrentTurn != last_turn) {
        last_turn = *CurrentTurn;
        since = now;
        return;
    }
    if (now - since < (DWORD)na_auto_turn * 1000) {
        return;
    }
    /*
    Re-arm BEFORE the call, not after. If ending the turn does not advance
    *CurrentTurn — a rejected end, or a turn that ends into another prompt — the
    next attempt is then one full interval away instead of one window message
    away, so a refusal costs a wait rather than becoming a spin that floods the
    log and starves the pump it is running on.
    */
    since = now;

    /*
    Clear the units that would raise the confirmation, BEFORE asking to end the turn.

    MEASURED 2026-08-01, by photographing the frozen Xvfb display: the thing that
    hung the run is the engine's own OPERATIONS DIRECTOR dialog -- "Some of our
    units have not yet moved this turn. Do you really want to end the turn now?"
    with Cancel / Yes, end the turn. It is drawn by the game, runs its own nested
    pump (terranx sat at ~55% CPU, not blocked), and ModWinProc is not called
    while it is up -- so Console_end_my_turn never returns and nothing of ours
    ever runs again.

    It cannot be answered, from inside or outside. In-process posting is out
    because we are not running; an external xdotool click onto the dialog was
    tried against a live frozen instance and CHANGED NOTHING, which extends
    headless-harness.md 3.0.2 (measured there on the file picker) to the game's
    own dialogs. So the only strategy left is the one 3.0.2 names: never open a
    modal.

    Hence skipping rather than answering. Console_skip is the engine's own "this
    unit is done", the same action the human would use, so the unmoved-unit
    condition is false by the time we ask and the dialog has no reason to appear.

    This IS a gameplay decision and is deliberately tied to -na-auto-turn rather
    than done unconditionally: a run that ends its own turns has, by construction,
    nobody to move units, so skipping them is what "unattended" already meant. An
    attended session never reaches this code.
    */
    int skipped = 0;
    for (int i = 0; i < *VehCount; i++) {
        VEH* v = &Vehs[i];
        if (v->faction_id != *CurrentPlayerFaction) {
            continue;
        }
        // veh_speed is in the same road-move units as moves_spent, so this is the
        // engine's own notion of "has movement left", not a re-derived one.
        if (v->moves_spent < veh_speed(i, 0)) {
            Console_skip(MapWin, i);
            skipped++;
        }
    }
    char detail[96];
    snprintf(detail, sizeof(detail), "Console_end_my_turn after skipping %d unit(s)", skipped);
    na_autoload_log("auto_end_turn", detail, 1);
    in_call = true;
    Console_end_my_turn(MapWin);
    in_call = false;
    // Reached only if the call returned, which before the skip loop it did not.
    na_autoload_log("auto_end_turn_returned", "", 1);
}

/*
econ.energy_sliders -- the split of 10 energy points across economy, labs and psych.

WHY THIS ONE FIRST, of the 27 ready surfaces: decision-inputs.md says low frequency and high
stakes, because that is where a model's judgement can pay for its latency. This fires once per
faction-turn, and the ratio it sets divides EVERY base's energy for the whole turn. Nothing else
in the ready bucket reaches as far per decision.

THE ACTION SPACE IS THE ENGINE'S, not ours. A legal split needs labs + psych <= 10 and the
economy remainder within energy_limit(faction_id) -- the same function mod_allocate_energy clamps
itself against, three lines above where this is called. Enumerating against our own idea of the
rules would drift from the engine silently, which is the failure the audit surface exists to
catch elsewhere.

Emitted as `native_choice` plus the legal set. No decision is taken and nothing is applied:
`applied` is "native" and `tier` is "deterministic", so a coverage report counts this as observed
and NOT as decided. Claiming otherwise would inflate the one number this project uses to say how
much of the game the brain actually drives.
*/
void na_observe_econ_energy_sliders(int faction_id) {
    if (!llm_enabled(faction_id)) {
        return;
    }
    Faction& plr = Factions[faction_id];
    const int limit = energy_limit(faction_id);
    const int labs = clamp((int)plr.SE_alloc_labs, 0, 10);
    const int psych = clamp((int)plr.SE_alloc_psych, 0, 10);

    NaBuf w;
    na_buf_init(&w);
    na_write_head(&w, "econ.energy_sliders", "turn", faction_id);
    na_buf_printf(&w, ",\"energy_limit\":%d", limit);
    na_buf_printf(&w, ",\"native_labs\":%d,\"native_psych\":%d", labs, psych);
    na_buf_printf(&w, ",\"native_econ\":%d", 10 - labs - psych);
    na_buf_puts(&w, ",\"native_choice_name\":\"");
    {
        char label[48];
        snprintf(label, sizeof(label), "econ %d / labs %d / psych %d", 10 - labs - psych, labs, psych);
        na_buf_escaped(&w, label);
    }
    na_buf_puts(&w, "\"");

    na_buf_puts(&w, ",\"action_space\":[");
    int offered = 0;
    for (int l = 0; l <= 10; l++) {
        for (int p = 0; l + p <= 10; p++) {
            const int e = 10 - l - p;
            // The engine's own constraint, asked of the engine.
            if (e > limit) {
                continue;
            }
            if (offered) {
                na_buf_puts(&w, ",");
            }
            na_buf_printf(&w, "{\"id\":\"alloc:%d-%d-%d\",\"action\":\"", e, l, p);
            char label[48];
            snprintf(label, sizeof(label), "econ %d / labs %d / psych %d", e, l, p);
            na_buf_escaped(&w, label);
            na_buf_printf(&w, "\",\"effects\":{\"labs_output\":%d}}", l);
            offered++;
        }
    }
    na_buf_printf(&w, "],\"offered\":%d", offered);

    na_write_metrics(&w, faction_id, -1);
    na_buf_puts(&w, ",\"tier\":\"deterministic\",\"applied\":\"native\"");
    na_buf_printf(&w, ",\"applied_item\":%d", labs);
    na_buf_puts(&w, "}");
    na_log_record(&w);
    na_buf_free(&w);
}

/*
=============================================================================
Per-faction policy overlay (docs/seats-and-policy.md, section 4, first cut)
=============================================================================

A seat sets a standing posture and Thinker's own AI executes under it. The orchestrator sends
the complete overlay on every `/turn` reply (na_policy.h has the shape); this keeps it in
na_policy[] and writes it into the per-faction fields the engine already has on an AI slot:
AI_fight/growth/tech/wealth/power, the strategy bits of player_flags, base_id_attack_target
and goals. They are read by the AI, set once at spawn and saved with the game, so steering
them needs no new seam.

WHERE IT APPLIES: only to a faction with llm_enabled() that is an AI slot. A human slot's
AI_* fields are not its posture, and a faction without an LLM seat has no one entitled to set
one. Anything else in the reply for such a faction is ignored, and its fields are restored.

RESTORE, so the overlay never outlives its seat. The first time a knob is applied the native
value is kept; when the knob leaves the overlay the native value goes back. If the engine (or a
game load) changed a field away from what was written, the new value is taken as the native
one, so a stale native is never written over the engine's own decision. base_id_attack_target
is the exception: the engine renumbers it when a base is destroyed, so its native value is
always -1, "no target", and the engine picks again.

WRITE-ONLY: nothing here sends any of this, or any AIPlans state, back to a seat.

EMPTY OVERLAY, BYTE-IDENTICAL: with no knob ever set nothing is written, nothing is logged.
*/
NaPolicy na_policy[MaxPlayerNum];
static char na_policy_hash[65];

struct NaPolicyApplied {
    uint32_t int_set;                     // int fields currently overlaid
    int32_t written[NA_PF_INT_COUNT];
    int32_t native[NA_PF_INT_COUNT];
    uint32_t flag_mask;                   // player_flags bits currently overlaid
    uint32_t flag_written;                // their written values, within flag_mask
    uint32_t flag_native;                 // their native values, within flag_mask
    int goal_count;                       // goals the overlay placed last turn
    NaPolicyGoal goals[NA_POLICY_MAX_GOALS];
};
static NaPolicyApplied na_policy_applied[MaxPlayerNum];

static int32_t* na_policy_field(Faction& plr, int field) {
    switch (field) {
        case NA_PF_AI_FIGHT: return &plr.AI_fight;
        case NA_PF_AI_GROWTH: return &plr.AI_growth;
        case NA_PF_AI_TECH: return &plr.AI_tech;
        case NA_PF_AI_WEALTH: return &plr.AI_wealth;
        case NA_PF_AI_POWER: return &plr.AI_power;
        case NA_PF_ATTACK_TARGET: return &plr.base_id_attack_target;
    }
    return nullptr;
}

// A target the engine itself would keep: an existing base of a faction this one is at war
// with (game.cpp clears base_id_attack_target otherwise, and a fight over it helps nobody).
static bool na_policy_target_ok(int faction_id, int base_id) {
    if (base_id < 0) {
        return true;
    }
    return base_id < *BaseCount && base_id < MaxBaseNum
        && at_war(faction_id, Bases[base_id].faction_id);
}

// add_goal without its thinker_enabled gate: that gate keeps Thinker's own planner from
// writing engine goal types, but these are the seat's, and the engine's AI reads them.
static void na_policy_place_goal(int faction_id, const NaPolicyGoal& g) {
    if (!mapsq(g.x, g.y)) {
        return;
    }
    Goal* goals = Factions[faction_id].goals;
    for (int i = 0; i < MaxGoalsNum; i++) {
        if (goals[i].type == g.type && goals[i].x == g.x && goals[i].y == g.y) {
            goals[i].priority = max(goals[i].priority, (int16_t)g.priority);
            return;
        }
    }
    int best_value = 0, goal_id = -1;
    for (int i = 0; i < MaxGoalsNum; i++) {
        if (goals[i].type < 0 || goals[i].priority < g.priority) {
            int value = goals[i].type >= 0 ? 0 : 1000;
            if (!value) {
                value = goals[i].priority > 0 ? (20 - goals[i].priority) : goals[i].priority + 100;
            }
            if (value > best_value) {
                best_value = value;
                goal_id = i;
            }
        }
    }
    if (goal_id >= 0) {
        goals[goal_id].type = (int16_t)g.type;
        goals[goal_id].priority = (int16_t)g.priority;
        goals[goal_id].x = g.x;
        goals[goal_id].y = g.y;
        goals[goal_id].base_id = -1;
    }
}

static bool na_policy_has_goal(const NaPolicy& p, const NaPolicyGoal& g) {
    for (int i = 0; p.goals_set && i < p.goal_count; i++) {
        if (p.goals[i].type == g.type && p.goals[i].x == g.x && p.goals[i].y == g.y) {
            return true;
        }
    }
    return false;
}

static void na_policy_apply_faction(int faction_id, const NaPolicy& want) {
    Faction& plr = Factions[faction_id];
    NaPolicyApplied& a = na_policy_applied[faction_id];

    for (int i = 0; i < NA_PF_INT_COUNT; i++) {
        const uint32_t bit = 1u << i;
        int32_t* v = na_policy_field(plr, i);
        const bool held = a.int_set & bit;
        const bool wanted = want.present && (want.int_set & bit)
            && (i != NA_PF_ATTACK_TARGET || na_policy_target_ok(faction_id, want.ints[i]));
        if (!held && !wanted) {
            continue;
        }
        if (!held || *v != a.written[i]) {
            a.native[i] = (i == NA_PF_ATTACK_TARGET) ? -1 : *v;
        }
        if (wanted) {
            *v = want.ints[i];
            a.written[i] = *v;
            a.int_set |= bit;
        } else {
            *v = a.native[i];
            a.int_set &= ~bit;
        }
    }

    const uint32_t want_mask = want.present ? want.flag_mask : 0;
    if (a.flag_mask || want_mask) {
        uint32_t pf = (uint32_t)plr.player_flags;
        const uint32_t moved = a.flag_mask & (pf ^ a.flag_written);
        a.flag_native = (a.flag_native & ~moved) | (pf & moved);
        const uint32_t released = a.flag_mask & ~want_mask;
        pf = (pf & ~released) | (a.flag_native & released);
        const uint32_t fresh = want_mask & ~a.flag_mask;
        a.flag_native = (a.flag_native & ~fresh) | (pf & fresh);
        a.flag_mask = want_mask;
        pf = (pf & ~want_mask) | (want.flag_bits & want_mask);
        a.flag_written = pf & want_mask;
        plr.player_flags = (int32_t)pf;
    }

    // Goals the overlay placed and no longer asks for are withdrawn; the rest are re-placed,
    // which keeps them ahead of wipe_goals' per-turn decay.
    for (int j = 0; j < a.goal_count; j++) {
        const NaPolicyGoal& old = a.goals[j];
        if (want.present && na_policy_has_goal(want, old)) {
            continue;
        }
        for (int i = 0; i < MaxGoalsNum; i++) {
            Goal& g = plr.goals[i];
            if (g.type == old.type && g.x == old.x && g.y == old.y) {
                g.type = AI_GOAL_UNUSED;
                g.priority = 0;
            }
        }
    }
    a.goal_count = 0;
    for (int j = 0; want.present && want.goals_set && j < want.goal_count; j++) {
        na_policy_place_goal(faction_id, want.goals[j]);
        a.goals[a.goal_count++] = want.goals[j];
    }
}

static bool na_policy_holds(int faction_id) {
    const NaPolicyApplied& a = na_policy_applied[faction_id];
    return a.int_set || a.flag_mask || a.goal_count;
}

/*
Apply the overlay a `/turn` reply carried. Called only with a reply in hand: when the POST
fails the engine keeps the overlay it is under, which is what the orchestrator last delivered.
*/
static void na_policy_receive(const char* reply) {
    NaPolicySet set;
    char why[96];
    const NaPolicyParse got = na_policy_parse(reply, &set, why, sizeof(why));

    bool held_before = false;
    for (int f = 1; f < MaxPlayerNum; f++) {
        held_before = held_before || na_policy_holds(f);
    }
    if (got == NA_POLICY_ABSENT && !held_before && !na_policy_hash[0]) {
        return;  // the empty overlay, and nothing to restore: touch nothing, log nothing
    }

    static const NaPolicy none = {};
    for (int f = 1; f < MaxPlayerNum; f++) {
        const bool allowed = llm_enabled(f) && !is_human(f);
        const NaPolicy& want = (allowed && set.faction[f].present) ? set.faction[f] : none;
        na_policy[f] = want;
        na_policy_apply_faction(f, want);
    }

    const char* hash = got == NA_POLICY_OK ? set.hash : "";
    const bool changed = strcmp(hash, na_policy_hash) != 0;
    strncpy(na_policy_hash, hash, sizeof(na_policy_hash) - 1);
    na_policy_hash[sizeof(na_policy_hash) - 1] = '\0';
    if (!changed && got != NA_POLICY_REFUSED) {
        return;
    }

    NaBuf w;
    na_buf_init(&w);
    na_buf_puts(&w, "{\"surface_id\":\"na.policy\",\"engine\":\"thinker\"");
    na_buf_printf(&w, ",\"event\":\"%s\"", got == NA_POLICY_REFUSED ? "refused" : "applied");
    na_buf_printf(&w, ",\"turn\":%d,\"run_id\":\"%s\"", *CurrentTurn + 1, na_run_id());
    na_buf_printf(&w, ",\"policy_hash\":\"%s\"", na_policy_hash);
    if (got == NA_POLICY_REFUSED) {
        na_buf_puts(&w, ",\"reason\":\"");
        na_buf_escaped(&w, why);
        na_buf_puts(&w, "\"");
    }
    na_buf_puts(&w, ",\"factions\":[");
    int n = 0;
    for (int f = 1; f < MaxPlayerNum; f++) {
        if (na_policy_holds(f)) {
            na_buf_printf(&w, "%s%d", n++ ? "," : "", f);
        }
    }
    na_buf_puts(&w, "]}");
    na_log_record(&w);
    na_buf_free(&w);
}

/*
Announce the coming turn's expected decisions.

The orchestrator cannot show an agent a turn it has not been told about: when base #1 is asked,
bases #2..#51 have not been POSTed and do not exist to its queue. So it can only ever offer the
oldest single decision, and an agent cannot weigh fifty bases against one pool of minerals.

WHAT IS FORECAST, and what is deliberately not. Only base.production, and only for bases owned by
a routed faction. That surface fires for every base every turn, so it is the one we can predict
honestly. faction.tech and faction.se fire conditionally — a tech choice only when research
completes — and listing them would be guessing; an entry that never arrives is indistinguishable
from a stuck adapter, so a wrong forecast is worse than a short one.

*CurrentTurn still names the turn that just finished here, so the announced turn is +1 and the
board this is built from is the previous turn's. That is exactly why the orchestrator treats the
set as a forecast: a base can be captured or starve before its decision would have been raised.

Bounded and fire-and-forget, like na_post_outcome and for the same reason: this is bookkeeping
about a turn that has not started, and a slow or absent collector must not delay the game.
*/
void na_announce_turn() {
    if (llm_endpoint.empty()) {
        return;
    }
    const int turn = *CurrentTurn + 1;

    NaBuf w;
    na_buf_init(&w);
    na_buf_printf(&w, "{\"turn\":%d", turn);
    na_buf_printf(&w, ",\"run_id\":\"%s\"", na_run_id());
    na_buf_puts(&w, ",\"expected\":[");

    int emitted = 0;
    for (int i = 0; i < *BaseCount && i < MaxBaseNum; i++) {
        const BASE& base = Bases[i];
        if (!llm_enabled(base.faction_id)) {
            continue;
        }
        if (emitted) {
            na_buf_puts(&w, ",");
        }
        na_buf_puts(&w, "{\"surface_id\":\"base.production\"");
        na_buf_printf(&w, ",\"faction_id\":%d,\"base_id\":%d", base.faction_id, i);
        na_buf_puts(&w, ",\"base\":\"");
        na_buf_escaped(&w, base.name);
        na_buf_puts(&w, "\"}");
        emitted++;
    }
    na_buf_puts(&w, "]}");

    if (!w.failed) {
        NaBuf resp;
        if (na_http_post(llm_endpoint.c_str(), "/turn", w.data, NA_OUTCOME_TIMEOUT_MS, &resp)) {
            // The reply carries the policy overlay (above), and lands before this turn's
            // decisions are made.
            na_policy_receive(resp.data);
            na_buf_free(&resp);
        }
    }
    na_buf_free(&w);
}

void na_exit_turn_check() {
    if (na_exit_turn <= 0 || *CurrentTurn < na_exit_turn) {
        return;
    }
    FILE* fp = na_log_open();
    if (fp) {
        fprintf(fp, "{\"surface_id\":\"na.exit_turn\",\"engine\":\"thinker\""
                    ",\"event\":\"turn_limit\",\"turn\":%d,\"limit\":%d}\n",
                *CurrentTurn, na_exit_turn);
        fflush(fp);
    }
    fprintf(stderr, "[thinker] -na-exit-turn %d reached after turn %d, exiting.\n",
            na_exit_turn, *CurrentTurn);
    fflush(stderr);
    na_log_close();
    flushlog();
    exit(NA_EXIT_TURN_LIMIT);
}

/*
=============================================================================
Command channel and in-process frame capture
=============================================================================

See neural.h for why this exists rather than driving the game from outside.
*/

static const char* NA_CMD_PATH = "na-command";
static const char* NA_CMD_RESULT = "na-command-result";

/*
Write the window's client area to a 24-bit BMP.

BMP rather than PNG because it needs no encoder: this has to work from a DLL
injected into a 1999 binary with nothing linked but user32/gdi32/winmm/psapi, and a
raw BMP is a header plus bottom-up BGR rows. Converting to PNG is the caller's job
and one ImageMagick invocation.

GetDIBits with a negative biHeight would give top-down rows, but not every driver
honours it, so this writes the natural bottom-up order that every BMP reader expects.
*/
static bool na_capture_bmp(HWND hwnd, const char* path) {
    if (!hwnd) {
        return false;
    }
    RECT rc;
    if (!GetClientRect(hwnd, &rc)) {
        return false;
    }
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) {
        return false;
    }

    HDC src = GetDC(hwnd);
    if (!src) {
        return false;
    }
    HDC mem = CreateCompatibleDC(src);
    HBITMAP bmp = CreateCompatibleBitmap(src, w, h);
    bool ok = false;

    if (mem && bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        if (BitBlt(mem, 0, 0, w, h, src, 0, 0, SRCCOPY)) {
            BITMAPINFO bi = {};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 24;
            bi.bmiHeader.biCompression = BI_RGB;

            // Rows are padded to a 4-byte boundary — the single most common way a
            // hand-rolled BMP writer produces a skewed image.
            const int stride = ((w * 3) + 3) & ~3;
            const size_t bytes = (size_t)stride * (size_t)h;
            unsigned char* pixels = (unsigned char*)malloc(bytes);

            if (pixels && GetDIBits(mem, bmp, 0, h, pixels, &bi, DIB_RGB_COLORS)) {
                FILE* fp = fopen(path, "wb");
                if (fp) {
                    BITMAPFILEHEADER fh = {};
                    fh.bfType = 0x4D42; // "BM"
                    fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER);
                    fh.bfSize = fh.bfOffBits + (DWORD)bytes;
                    fwrite(&fh, sizeof(fh), 1, fp);
                    fwrite(&bi.bmiHeader, sizeof(BITMAPINFOHEADER), 1, fp);
                    fwrite(pixels, 1, bytes, fp);
                    fclose(fp);
                    ok = true;
                }
            }
            free(pixels);
        }
        SelectObject(mem, old);
    }
    if (bmp) { DeleteObject(bmp); }
    if (mem) { DeleteDC(mem); }
    ReleaseDC(hwnd, src);
    return ok;
}

// Report the outcome so the caller can tell "not processed yet" from "failed".
static void na_cmd_result(const char* cmd, const char* detail, bool ok) {
    FILE* fp = fopen(NA_CMD_RESULT, "wt");
    if (!fp) {
        return;
    }
    fputs("{\"command\":\"", fp);
    na_write_escaped(fp, cmd);
    fputs("\",\"detail\":\"", fp);
    na_write_escaped(fp, detail);
    fprintf(fp, "\",\"ok\":%s", ok ? "true" : "false");
    fprintf(fp, ",\"turn\":%d", *CurrentTurn);
    fprintf(fp, ",\"halted\":%d}\n", *GameHalted);
    fclose(fp);
}

/*
May this faction be given an order right now?

Three questions, and they fail differently on purpose — an agent that is told only "refused"
cannot tell a mistake it should fix from a wait it should simply repeat.

  halted        the game is in a modal or between states. Try again.
  not routed    llm_factions does not include this faction. A CONFIGURATION error: repeating it
                will never work, and the agent should stop rather than spin.
  not its turn  ordering another faction's units during their turn is not a rules question, it
                is a fairness one. Refused flatly.

The turn check is the load-bearing one. This tick runs whenever the window pumps, INCLUDING
while another faction is being processed, so without it an agent could order units on someone
else's turn — which the engine would in some cases happily do.
*/
static NaPolicyState na_policy_state() {
    NaPolicyState s;
    s.halted = *GameHalted;
    s.routed_mask = conf.na.llm_factions;
    s.current_faction = *CurrentPlayerFaction;
    s.operator_verbs = conf.na.operator_verbs;
    return s;
}

// The decision itself lives in na_order_policy.h so it can be tested without a game.
static bool na_order_gate(int faction_id, char* why, size_t n) {
    return na_policy_order(na_policy_state(), faction_id, why, n);
}

/*
Operator verbs (aegis-8fye.9): the apply* family and the fixture verbs. Refused with a reason
unless na_operator_verbs=1. Checked before anything is parsed, so a refused seat gets no
information about the board out of a validation message.
*/
static bool na_operator_gate(const char* verb) {
    char why[160];
    if (na_policy_operator(na_policy_state(), verb, why, sizeof(why))) {
        return true;
    }
    na_cmd_result(verb, why, false);
    return false;
}

// Gate an apply* verb on the faction DERIVED from its entity; reports the refusal itself.
static bool na_apply_gate(const char* verb, int faction_id) {
    char why[160];
    if (na_order_gate(faction_id, why, sizeof(why))) {
        return true;
    }
    na_cmd_result(verb, why, false);
    return false;
}

/*
`move <veh_id> <x> <y>` · `skip <veh_id>` · `build <base_id> <item_id>`

Ownership is checked before the gate so the message names the real problem: a veh id belonging
to another faction is a mistake in the agent's model of the board, not a timing issue, and
reporting it as "not your turn" would send someone looking in the wrong place.
*/
static bool na_order_exec(const char* line, char* verb_out, size_t verb_n, char* why, size_t why_n) {
    snprintf(verb_out, verb_n, "%s", "order");
    why[0] = '\0';

    if (strncmp(line, "move ", 5) == 0) {
        int veh_id = -1, x = -1, y = -1;
        if (sscanf(line + 5, "%d %d %d", &veh_id, &x, &y) != 3) {
            snprintf(verb_out, verb_n, "move");
            snprintf(why, why_n, "expected: move <veh_id> <x> <y>");
            return false;
        }
        if (veh_id < 0 || veh_id >= *VehCount) {
            snprintf(why, why_n, "no veh %d (0 <= veh_id < %d)", veh_id, *VehCount);
            snprintf(verb_out, verb_n, "move");
            return false;
        }
        const int fid = Vehs[veh_id].faction_id;
        if (!na_order_gate(fid, why, why_n)) {
            snprintf(verb_out, verb_n, "move");
            return false;
        }
        if (x < 0 || y < 0 || x >= *MapAreaX || y >= *MapAreaY) {
            snprintf(why, why_n, "tile (%d,%d) is off the map", x, y);
            snprintf(verb_out, verb_n, "move");
            return false;
        }
        /*
        FAIR PLAY. Refuse a destination this faction has not explored.

        Worth stating precisely, because the design doc got this wrong first: there is NO
        tile-visibility gate on the orchestrator side. `fog.py` filters the foreign-DIPLOMACY
        feed and nothing else, so this is not a second line of defence behind an existing check —
        for tiles it is the only one there is.

        It does not make an agent's knowledge fog-clean; knowledge arrives in the world view and
        is that path's problem. What it stops is the concrete cheat available through this door:
        ordering a unit onto a square the faction has never seen. `is_known` is the engine's own
        answer, so a rules change moves this with it.
        */
        if (!is_known(x, y, fid)) {
            snprintf(why, why_n, "faction %d has not explored tile (%d,%d)", fid, x, y);
            snprintf(verb_out, verb_n, "move");
            return false;
        }
        /*
        The engine's own mover.

        It has NO FAILURE PATH: it writes waypoint_x/y and ORDER_MOVE_TO and returns a VEH_*
        status constant (VEH_SYNC == 0), not a success flag. So there is nothing here to test,
        and reporting the return as `rc=%d` — which this did until a live run — invited every
        reader to see `rc=0` and conclude the move had failed. A status constant printed where a
        result code is expected is a lie told by formatting.

        The wording also has to be honest about WHEN: this sets a destination order. The unit
        has not gone anywhere yet, and will not until movement is processed. "veh 11 -> (20,20)"
        read as arrival; it never was.
        */
        set_move_to(veh_id, x, y);
        snprintf(why, why_n, "veh %d ordered to (%d,%d); moves when movement is processed",
                 veh_id, x, y);
        snprintf(verb_out, verb_n, "move");
        return true;
    }

    if (strncmp(line, "skip ", 5) == 0) {
        int veh_id = -1;
        if (sscanf(line + 5, "%d", &veh_id) != 1) {
            snprintf(verb_out, verb_n, "skip");
            snprintf(why, why_n, "expected: skip <veh_id>");
            return false;
        }
        if (veh_id < 0 || veh_id >= *VehCount) {
            snprintf(why, why_n, "no veh %d (0 <= veh_id < %d)", veh_id, *VehCount);
            snprintf(verb_out, verb_n, "skip");
            return false;
        }
        const int fid = Vehs[veh_id].faction_id;
        if (!na_order_gate(fid, why, why_n)) {
            snprintf(verb_out, verb_n, "skip");
            return false;
        }
        mod_veh_skip(veh_id);
        snprintf(why, why_n, "veh %d ends its turn", veh_id);
        snprintf(verb_out, verb_n, "skip");
        return true;
    }

    if (strncmp(line, "build ", 6) == 0) {
        int base_id = -1, item = 0;
        if (sscanf(line + 6, "%d %d", &base_id, &item) != 2) {
            snprintf(verb_out, verb_n, "build");
            snprintf(why, why_n, "expected: build <base_id> <item_id>");
            return false;
        }
        if (base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
            snprintf(why, why_n, "no base %d (0 <= base_id < %d)", base_id, *BaseCount);
            snprintf(verb_out, verb_n, "build");
            return false;
        }
        const int fid = Bases[base_id].faction_id;
        if (!na_order_gate(fid, why, why_n)) {
            snprintf(verb_out, verb_n, "build");
            return false;
        }
        // The same availability test the decision path applies to a brain's answer. An agent
        // acting out of cycle gets no weaker a check than one answering when asked.
        if (!na_item_is_legal(base_id, item)) {
            snprintf(why, why_n, "item %d is not buildable at base %d", item, base_id);
            snprintf(verb_out, verb_n, "build");
            return false;
        }
        mod_base_change(base_id, item);
        /*
        Read it back. mod_base_change writes queue_items[0] and a later engine path may not keep
        it — which is exactly the divergence na_verify_base_production exists to catch on the
        decision path. An order channel that reported success from the fact that it called a
        setter would be the same trap with a new surface.
        */
        const int actual = Bases[base_id].item();
        if (actual != item) {
            snprintf(why, why_n, "base %d did not keep item %d (has %d)", base_id, item, actual);
            snprintf(verb_out, verb_n, "build");
            return false;
        }
        // The cache is what the replay path serves for the rest of this base-turn. Leaving it
        // stale would let a replay quietly undo an order the agent just gave and was told
        // succeeded.
        na_cache_put(base_id, item);
        snprintf(why, why_n, "base %d builds %.40s", base_id, prod_name(item));
        snprintf(verb_out, verb_n, "build");
        return true;
    }

    snprintf(why, why_n, "unknown order verb");
    return false;
}

/*
Run a batch of order lines and write ONE result carrying every outcome.

Why batching exists: the channel is one file polled at 4 Hz, so an order costs a quarter-second
round trip and fifty units cost twelve seconds of a turn. That is the difference between an agent
that can move an army and one that can move a squad.

Why the result is a single object with a `results` array, rather than one file per order: the
result file is a single slot that the next write overwrites. Writing N results would mean N-1 of
them are destroyed before anyone reads them — and a caller that reads the survivor learns the
outcome of one order and nothing about the others, which is worse than not batching at all.

`ok` on the envelope is true only when EVERY order succeeded. A batch that half-worked is not a
success, and flattening it to one boolean is exactly how a partial failure becomes invisible;
the per-order entries are what a caller must actually read.

Bounded at NA_ORDER_BATCH_MAX because this runs on the window procedure. A caller that sends
more gets the first NA_ORDER_BATCH_MAX executed and is TOLD how many were dropped, rather than
having the tail silently ignored.
*/
static const int NA_ORDER_BATCH_MAX = 32;

static void na_order_batch(char lines[][256], int count, int dropped) {
    NaBuf o;
    na_buf_init(&o);
    na_buf_puts(&o, "{\"command\":\"batch\",\"results\":[");

    bool all_ok = true;
    for (int i = 0; i < count; i++) {
        char verb[32];
        char why[160];
        const bool ok = na_order_exec(lines[i], verb, sizeof(verb), why, sizeof(why));
        all_ok = all_ok && ok;
        if (i) {
            na_buf_puts(&o, ",");
        }
        na_buf_puts(&o, "{\"command\":\"");
        na_buf_escaped(&o, verb);
        na_buf_puts(&o, "\",\"detail\":\"");
        na_buf_escaped(&o, why);
        na_buf_printf(&o, "\",\"ok\":%s}", ok ? "true" : "false");
    }
    na_buf_printf(&o, "],\"count\":%d,\"dropped\":%d", count, dropped);
    na_buf_printf(&o, ",\"ok\":%s", all_ok && dropped == 0 ? "true" : "false");
    na_buf_printf(&o, ",\"turn\":%d,\"halted\":%d}", *CurrentTurn, *GameHalted);

    FILE* fp = fopen(NA_CMD_RESULT, "wt");
    if (fp) {
        if (!o.failed) {
            fputs(o.data, fp);
            fputs("\n", fp);
        }
        fclose(fp);
    }
    na_buf_free(&o);
}

/*
================================================================================================
In-game dialogs as decision points — invariant 7, na-4lr.

"Intercept in-game dialogs; never blanket-suppress them. They are decision points." Council
votes, diplomacy offers, random events and pact proposals all arrive as `popp` dialogs, and
each is a surface the brain should eventually own.

HOW THIS IS CENTRAL WITHOUT PATCHING THE BINARY. `popp` is not a symbol Thinker calls directly
— engine.h declares `extern Fpopp popp` and engine.cpp binds it to an address. Every one of the
~50 `popp(...)` calls in this fork's own source therefore goes THROUGH that pointer, so
installing a wrapper into the variable intercepts all of them at once. That is the whole hook:
no `write_call` per site, no prologue detour, nothing that needs the game binary present to
build or reason about.

WHAT IT DOES NOT REACH, stated plainly because the difference matters and is invisible from
here: dialogs the ENGINE raises from its own code call the real function directly and never
touch this pointer. Reaching those needs each call site's address, which needs the binary —
which this repository deliberately does not have (invariant 8). So this is central over
Thinker's dialogs, not over every dialog the game can show, and `na_dialog_stats` reports what
was actually seen rather than letting the gap pass as an empty inventory.

NOTHING IS SUPPRESSED. The wrapper's return value is the engine's, unmodified, on every path
including the ones it does not recognise. Invariant 7 forbids blanket suppression, and the
fatal-error MessageBoxA that `na_message_box` handles is a different function entirely and is
untouched by any of this.

THE TABLE IS EVIDENCE, NOT GUESSWORK. Every entry below is a (file, label) pair that appears in
this fork's source — grep for it. Filling the table with plausible-looking labels from memory
would produce a map that matches nothing while looking like coverage, which is the exact
failure this project has already paid for twice (a policy in the wrong namespace, a Cargo
feature that made the parser silently inert). An unrecognised dialog is therefore RECORDED as
unmapped rather than dropped, so the real inventory can be built from a real game instead of
invented here.
================================================================================================
*/

enum NaDialogKind {
    /*
    Menu and file-picker chrome. Not a decision, and deliberately never recorded: the main
    menu opens on every launch and would bury the log. na-4lr is explicit that automating
    this class is throwaway work.
    */
    NA_DIALOG_CHROME,
    //: A decision surface. Recorded with its surface_id and the engine's own answer.
    NA_DIALOG_DECISION,
    /*
    A one-button NOTICE — "this happened to you" rather than "do you want to". Recorded like a
    decision, and additionally AUTO-ANSWERABLE in a headless run.

    The distinction is semantic, not structural: every one of these is raised with the same
    popp(file, label, 0, image, 0) shape as a real question, so nothing in the call tells them
    apart. It is drawn from what the label MEANS at its call site — a probe team was discovered,
    a project was seized — and each is grep-able in this fork.
    */
    NA_DIALOG_NOTICE,
};

struct NaDialogEntry {
    const char* file;   // nullptr matches any file — the label alone is distinctive.
    const char* label;
    const char* surface_id;  // nullptr for chrome.
    NaDialogKind kind;
    /*
    THE BUTTON MAPPING, and it is deliberately absent everywhere.

    Routing a dialog to the brain means RETURNING a button index, and which index means "yes"
    is defined in the game's own text file, keyed by label — data this project does not ship
    (invariant 8). So the mechanism below is complete and the mapping is empty: -1 means "not
    known", and a dialog with -1 is NEVER routed no matter how it is configured.

    Filling these in is two integers per dialog, done by someone with an install, verified with
    the `dialog-buttons` probe. That is a deliberately small and checkable job. Guessing them
    here would be the same class of mistake as inventing an action space — except the failure
    would be silent and would take real actions in a real game, which is why the default refuses
    rather than assumes.
    */
    int button_affirm;
    int button_decline;
};

/*
Only pairs that appear in this fork's source. `surface_id` values come from the frozen registry
in `orchestrator/src/neural_amplifier/surfaces.py`; a value not in that registry would be
dropped by the orchestrator as unknown.

`file` is nullptr wherever the fork passes `ScriptFile` — a runtime variable whose value is a
game data file we do not ship, so matching on the label alone is what can actually be checked.
The labels are distinctive enough that this is not a real ambiguity.
*/
static const NaDialogEntry NaDialogTable[] = {
    // Chrome. gui.cpp and basewin.cpp raise these through "modmenu".
    {"modmenu", "MAINMENU",   nullptr, NA_DIALOG_CHROME, -1, -1},
    {"modmenu", "GAMEMENU",   nullptr, NA_DIALOG_CHROME, -1, -1},
    {"modmenu", "STATS",      nullptr, NA_DIALOG_CHROME, -1, -1},
    {"modmenu", "GENERIC",    nullptr, NA_DIALOG_CHROME, -1, -1},

    // Decisions. Each label is grep-able in this fork; each surface_id is in the registry.
    {"modmenu", "NERVESTAPLE2",    "base.staple",        NA_DIALOG_DECISION, -1, -1},
    {nullptr,   "CORNERFOILED",    "econ.corner_market", NA_DIALOG_NOTICE, -1, -1},
    {nullptr,   "CORNERTHEMFOIL",  "econ.corner_market", NA_DIALOG_NOTICE, -1, -1},
    {nullptr,   "CORNERTHEMFOILED","econ.corner_market", NA_DIALOG_NOTICE, -1, -1},
    {nullptr,   "SURVIVEPROJECT",  "base.project",       NA_DIALOG_NOTICE, -1, -1},
    {nullptr,   "HALTPROJECT",     "base.project",       NA_DIALOG_NOTICE, -1, -1},
    {nullptr,   "SEIZEPROJECT",    "base.project",       NA_DIALOG_NOTICE, -1, -1},
    {nullptr,   "LOSEPROJECT",     "base.project",       NA_DIALOG_NOTICE, -1, -1},
    {nullptr,   "CALLSCOUNCIL",    "council.call",       NA_DIALOG_NOTICE, -1, -1},
    {"modmenu", "SPYFOUND",        "probe.action",       NA_DIALOG_NOTICE, -1, -1},
    {"modmenu", "SPYLOST",         "probe.action",       NA_DIALOG_NOTICE, -1, -1},

    // demand_withdrawal constructs GETOUT1..5 at run time. Script.txt defines the same
    // three zero-based buttons for every variant: comply, demand reciprocity, refuse.
    {nullptr,   "GETOUT1",          "diplo.tribute",      NA_DIALOG_DECISION, 0, 2},
    {nullptr,   "GETOUT2",          "diplo.tribute",      NA_DIALOG_DECISION, 0, 2},
    {nullptr,   "GETOUT3",          "diplo.tribute",      NA_DIALOG_DECISION, 0, 2},
    {nullptr,   "GETOUT4",          "diplo.tribute",      NA_DIALOG_DECISION, 0, 2},
    {nullptr,   "GETOUT5",          "diplo.tribute",      NA_DIALOG_DECISION, 0, 2},

    // Script.txt/#COMM: yes (0), no/close channel (1), profile (2).  It has no brain
    // surface yet; unattended play takes the explicit decline rather than entering the
    // faction-conversation UI, whose separate prompts would only move the wedge downstream.
    {nullptr,   "COMM",              nullptr,               NA_DIALOG_DECISION, 0, 1},

    // The candidate rows are added dynamically after Popup_start returns.  Its decision is
    // therefore routed at the following BasePop_exec_3 call, not here.
    {nullptr,   "GOVVOTE",          "council.vote",       NA_DIALOG_DECISION, -1, -1},
};

static const int NaDialogTableSize = (int)(sizeof(NaDialogTable) / sizeof(NaDialogTable[0]));

//: What the wrapper actually saw. Reported by the `dialog-stats` probe, because "the table
//: matched nothing" and "no dialog was raised" are different facts and only one is a bug.
static int na_dialog_seen = 0;
static int na_dialog_unmapped = 0;
//: How many dialogs this run answered on the game's behalf. Reported by `dialog-stats`,
//: because "the run finished" reads very differently if it answered forty dialogs to get there.
static int na_dialog_auto_answered = 0;
//: Routed to the brain, and refused-and-fell-through. Both reported by `dialog-stats`, because
//: "routing is on" and "routing is doing anything" are different facts and the second is the
//: one that matters.
static int na_dialog_routed = 0;
static int na_dialog_route_refused = 0;

//: The engine's own popp, captured at install time. Held separately so the wrapper calls the
//: ENGINE and not the pointer it just installed itself into — which would recurse forever.
static Fpopp na_engine_popp = nullptr;
static FPopup_start na_engine_popup_start = nullptr;
static FNetMsg_pop na_engine_netmsg_pop = nullptr;
//: Dialogs that arrived through NetMsg_pop rather than the popp subsystem. Reported separately
//: by `dialog-stats` because merging it into `seen` would hide WHICH door a dialog used, and
//: which door it used is the whole finding of aegis-us0fb.
static int na_dialog_netmsg = 0;
static int na_dialog_netmsg2 = 0;
static FNetMsg_pop_2 na_engine_netmsg_pop_2 = nullptr;
static FBasePop_exec_3 na_engine_dialog_exec = nullptr;
static Popup* na_pending_dialog = nullptr;
static const NaDialogEntry* na_pending_dialog_entry = nullptr;
static char na_pending_dialog_file[80];
static char na_pending_dialog_label[80];
static int na_council_open_picker_ticks = 0;
static int na_council_close_result_ticks = 0;

/*
base.hurry routing census (na-4zs). See the note in neural.h for why this is counted.

Three counters, because three different facts are wanted and no two of them can be derived from
each other:

  observed  entries to na_base_hurry_observed — the patched call site actually firing
  upkeep    entries to mod_base_hurry from mod_base_upkeep's direct call, the UNWATCHED door
  raw       entries to mod_base_hurry from anywhere at all, including the observer's own
            stand-down paths — the denominator, and the control that says the instrument is
            wired: a run with raw == 0 has measured nothing, whatever the other two say

`double` is the second question the bead asks: the same base reaching the unwatched door in a
turn it had ALREADY been observed in. That is the double-count risk, and it is not implied by
`observed > 0 && upkeep > 0` — those can be different bases, or the same base on different
turns, neither of which is a double count.

Indexed like na_seq_count and invalidated the same way, on turn change.
*/
static int na_hurry_observed = 0;
static int na_hurry_upkeep = 0;
static int na_hurry_raw = 0;
static int na_hurry_double = 0;
static int na_hurry_seen_turn[MaxBaseNum];
static bool na_hurry_seen_init = false;

static void na_hurry_seen_ensure() {
    if (!na_hurry_seen_init) {
        for (int i = 0; i < MaxBaseNum; i++) {
            na_hurry_seen_turn[i] = -1;
        }
        na_hurry_seen_init = true;
    }
}

void na_hurry_note_observed(int base_id) {
    na_hurry_observed++;
    if (base_id < 0 || base_id >= MaxBaseNum) {
        return;
    }
    na_hurry_seen_ensure();
    na_hurry_seen_turn[base_id] = *CurrentTurn;
}

void na_hurry_note_raw() {
    na_hurry_raw++;
}

void na_hurry_note_upkeep(int base_id) {
    na_hurry_upkeep++;
    if (base_id < 0 || base_id >= MaxBaseNum) {
        return;
    }
    na_hurry_seen_ensure();
    if (na_hurry_seen_turn[base_id] == *CurrentTurn) {
        na_hurry_double++;
    }
}

static const NaDialogEntry* na_dialog_lookup(const char* file, const char* label) {
    if (!label) {
        return nullptr;
    }
    for (int i = 0; i < NaDialogTableSize; i++) {
        const NaDialogEntry& e = NaDialogTable[i];
        if (strcmp(e.label, label) != 0) {
            continue;
        }
        // A nullptr file in the table matches any caller; a named one must agree.
        if (e.file && (!file || strcmp(e.file, file) != 0)) {
            continue;
        }
        return &e;
    }
    return nullptr;
}

/*
A dialog observation. Still NOT a world view, and the reason has changed — read the change.

This said the hook "cannot build" an action space because the buttons live in a game text file
we do not ship. The premise was right and the conclusion was wrong: we do not ship the file and
we do not need to, because the adapter runs inside the game's own process in the game's own
directory and popp hands us the file's name. `na_dialog_options` above reads it, so the record
now CARRIES the action space where the label has one.

What it still is not is a world view: no `tier`, no `applied`, no grounding, and the harvester
is documented to skip this shape rather than mistake it for a capture. That distinction was
always about the CONTRACT, not about the buttons — but as written, the missing buttons read as
the reason, and that is what kept the routing half of na-4lr shelved as externally blocked.
*/
/*
The dialog's ACTION SPACE, read from the player's own install at run time (na-4lr).

This bead recorded the action space as an EXTERNAL blocker — "the buttons live in a game text
file keyed by label, which is data we do not ship" — and treated that as the end of the matter.
The first half is true and the conclusion does not follow: we do not ship the file, and we do
not need to. The adapter runs inside the game's own process, in the game's own directory, and
the popp call hands us the script file's name as its first argument. The player's install has
the file; reading it is not shipping it, and invariant 8 is about what this repo contains.

MEASURED format (Script.txt, 4758 labels, CRLF):

    #GOVCITIZENS                <- the label
    #xs 440                     <- directives, always immediately after
    #caption Operations Director
    The Governor of $BASENAME0 is currently controlling citizen     <- prose
    placement there. Do you wish to assume personal control?
                                <- ONE blank line
    Never mind.                 <- the options, in button order
    Assume personal control.
                                <- blank, or the next #LABEL

The blank line is the whole grammar and it is load-bearing in both directions. `#PSYCHREQUEST`
has prose, a blank, and then the NEXT label — zero options, an engine-supplied OK. `#ENDOFTURN`
has two lines of prose that read exactly like two buttons ("All units have moved." / "Press
ENTER for next turn.") and are not. A parser that took "the last non-blank group before the next
label" would offer the brain that pair as a choice.

Three outcomes, deliberately distinguishable, because they need different responses:

    no `option_count`           the label was not found — the table or the file is wrong
    `option_count: 0`           found, and it is a notice; there is nothing to choose
    `option_count: N` + options a real action space

and `options_source: "unreadable"` when the file itself would not open, which is neither of the
three and must not read as "this dialog has no options".

popp returns a ZERO-BASED index into this list. Evidence rather than assumption: at
base.cpp's GOVPROJECT call site the engine loops while `value != 3` to show Datalinks — the
fourth option — treats any nonzero value as a refusal, and clears the faction-wide advisory
only when `value > 1`, which is the third. That is the 0-based reading and no other.
*/
static void na_dialog_options(NaBuf* w, const char* file, const char* label) {
    if (!w || !file || !*file || !label || !*label) {
        return;
    }
    char path[300];
    snprintf(path, sizeof(path), "%s", file);
    if (!strchr(path, '.')) {
        // ScriptFile is "SCRIPT" with no extension; Wine resolves the case for us.
        strncat(path, ".txt", sizeof(path) - strlen(path) - 1);
    }
    FILE* fh = fopen(path, "rb");
    if (!fh) {
        na_buf_puts(w, ",\"options_source\":\"unreadable\"");
        return;
    }
    char want[160];
    snprintf(want, sizeof(want), "#%s", label);
    char line[1024];
    bool found = false;
    bool in_prose = false;
    bool in_options = false;
    bool opened = false;
    int count = 0;
    while (fgets(line, sizeof(line), fh)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (!found) {
            found = (strcmp(line, want) == 0);
            continue;
        }
        if (!in_prose && !in_options) {
            if (line[0] == '#') {
                continue;   // #xs / #caption and friends
            }
            in_prose = true;
        }
        if (in_prose) {
            if (n == 0) {
                in_prose = false;
                in_options = true;
            } else if (line[0] == '#') {
                break;      // ran straight into the next label: no options at all
            }
            continue;
        }
        if (n == 0 || line[0] == '#') {
            break;
        }
        if (!opened) {
            na_buf_puts(w, ",\"options\":[");
            opened = true;
        } else {
            na_buf_puts(w, ",");
        }
        na_buf_puts(w, "\"");
        na_buf_escaped(w, line);
        na_buf_puts(w, "\"");
        count++;
    }
    fclose(fh);
    if (opened) {
        na_buf_puts(w, "]");
    }
    if (found) {
        na_buf_printf(w, ",\"option_count\":%d", count);
    }
}

static void na_write_dialog(NaBuf* w, const NaDialogEntry* entry, const char* file,
                            const char* label, int chosen) {
    const int faction_id = *CurrentPlayerFaction;
    na_buf_puts(w, "{\"record\":\"dialog\",\"engine\":\"thinker\"");
    na_buf_printf(w, ",\"turn\":%d,\"faction_id\":%d", *CurrentTurn, faction_id);
    na_buf_puts(w, ",\"dialog_file\":\"");
    na_buf_escaped(w, file ? file : "");
    na_buf_puts(w, "\",\"dialog_label\":\"");
    na_buf_escaped(w, label ? label : "");
    na_buf_puts(w, "\"");
    if (entry && entry->surface_id) {
        na_buf_printf(w, ",\"surface_id\":\"%s\"", entry->surface_id);
    }
    // The engine's answer: popp returns the button index. Recorded for the same reason
    // base.retool records native_choice — a surface with no baseline written down cannot be
    // measured against a brain later.
    na_buf_printf(w, ",\"native_choice\":%d", chosen);
    na_dialog_options(w, file, label);
    na_buf_printf(w, ",\"mapped\":%s}", entry ? "true" : "false");
}

/*
The same record with `auto_answered` set. A separate entry point rather than a parameter on
na_observe_dialog, so the ordinary observation path cannot accidentally claim a dialog was
auto-answered, and so grepping the log for who answered is unambiguous.
*/
/*
A dialog the BRAIN answered. Distinct from both the observation and the auto-answer records for
the same reason those are distinct from each other: three different parties can answer a dialog
— the engine, the harness, and the model — and a log that cannot say which is not a record of
what happened.
*/
void na_observe_dialog_routed(const char* file, const char* label, int chosen) {
    const NaDialogEntry* entry = na_dialog_lookup(file, label);
    na_dialog_seen++;
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_write_dialog(w, entry, file, label, chosen);
    if (!w->failed && w->data) {
        const size_t len = strlen(w->data);
        if (len > 0 && w->data[len - 1] == '}') {
            w->data[len - 1] = '\0';
            w->len = len - 1;
            na_buf_puts(w, ",\"tier\":\"llm\",\"applied\":\"llm\"}");
        }
    }
    na_log_record(w);
    na_buf_free(w);
}

void na_observe_dialog_auto(const char* file, const char* label, int chosen) {
    const NaDialogEntry* entry = na_dialog_lookup(file, label);
    na_dialog_seen++;
    if (!entry) {
        na_dialog_unmapped++;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_write_dialog(w, entry, file, label, chosen);
    // Rewrite the closing brace as a field: the builder closes the object, and this record
    // needs one more fact than it knows about.
    if (!w->failed && w->data) {
        const size_t len = strlen(w->data);
        if (len > 0 && w->data[len - 1] == '}') {
            w->data[len - 1] = '\0';
            w->len = len - 1;
            na_buf_puts(w, ",\"auto_answered\":true}");
        }
    }
    na_log_record(w);
    na_buf_free(w);
}

void na_observe_dialog(const char* file, const char* label, int chosen) {
    const NaDialogEntry* entry = na_dialog_lookup(file, label);
    if (entry && entry->kind == NA_DIALOG_CHROME) {
        return;
    }
    na_dialog_seen++;
    if (!entry) {
        na_dialog_unmapped++;
    }
    NaBuf wb;
    NaBuf* w = &wb;
    na_buf_init(w);
    na_write_dialog(w, entry, file, label, chosen);
    na_log_record(w);
    na_buf_free(w);
}

/*
The hook itself records BEFORE it calls through.  BasePop_exec_3 draws the modal and waits for
an answer; in a headless run that call may never return.  Recording afterwards made the one
dialog that wedged the run structurally invisible (`seen=0`), while recording only dialogs that
had already been dismissed.  `native_choice=-1` means the answer does not exist yet.

Reads `conf.na.dialog_observe` per call rather than deciding at install time, so the flag can
be toggled without a restart and so an unconfigured build does exactly what it did before.
*/
/*
Route a dialog to the brain and return the button it chose — na-4lr's third disposition.

Returns -1 when the dialog was NOT routed, and every caller treats that as "fall through to the
engine". Refuses, in this order:

  no button mapping      The dialog's affirm/decline indices are unknown. This is the default
                         for every entry, because the mapping lives in game text files this
                         project does not ship. Refusing here is the whole reason routing is
                         safe to have built at all: a guessed index would take a real action in
                         a real game, silently.
  not a DECISION         A notice has nothing to decide, and chrome is not a decision at all.
  no surface             Nothing to post; the orchestrator keys on surface_id.
  no reply, or a reply
  naming something the
  action space did not
  offer                  Invariant 1. The brain cannot name a move the engine did not offer,
                         and a routed dialog is not an exception to that.

Every refusal falls through to the engine, which is invariant 9: a slow, broken or confused
brain costs a decision, never a turn.

Only base.staple is wired to a world view today, because it is the only DECISION in the table
and its emitter already exists. That is deliberate: a per-dialog action space is per-dialog
work, and inventing one for a dialog nobody has looked at would be the same mistake as guessing
its buttons.
*/
extern volatile int na_withdraw_target;
extern volatile int na_withdraw_until;

static int na_route_dialog(const NaDialogEntry* entry, int base_id) {
    if (!entry || entry->kind != NA_DIALOG_DECISION || !entry->surface_id) {
        return -1;
    }
    if (entry->button_affirm < 0 || entry->button_decline < 0) {
        // The expected path today, and it is not a failure — it is the mapping being honest
        // about not existing. Logged once per dialog so a run says why it did not route.
        na_dialog_route_refused++;
        return -1;
    }
    NaBuf w;
    na_buf_init(&w);
    const bool staple = strcmp(entry->surface_id, "base.staple") == 0;
    const bool withdrawal = strcmp(entry->surface_id, "diplo.tribute") == 0;
    if (staple) {
        if (base_id < 0 || base_id >= *BaseCount) {
            na_dialog_route_refused++;
            return -1;
        }
        // The SAME world view base.staple already emits — not a second description of one
        // decision. `stapled` is false because nothing has been chosen yet; this is the ask.
        na_build_base_staple(&w, base_id, false);
    } else if (withdrawal) {
        const int faction_id = *CurrentPlayerFaction;
        const int target_id = *DiploSecondFaction;
        if (faction_id <= 0 || faction_id >= MaxPlayerNum
            || target_id <= 0 || target_id >= MaxPlayerNum || target_id == faction_id) {
            na_dialog_route_refused++;
            return -1;
        }
        na_write_head(&w, "diplo.tribute", "turn", faction_id);
        na_write_metrics(&w, faction_id, -1);
        na_buf_printf(&w, ",\"target_faction_id\":%d,\"target_faction\":\"", target_id);
        na_buf_escaped(&w, MFactions[target_id].noun_faction);
        na_buf_puts(&w, "\",\"subjects\":[\"");
        na_buf_escaped(&w, MFactions[target_id].noun_faction);
        na_buf_puts(&w, "\"],\"action_space\":["
                       "{\"id\":\"withdraw:comply\",\"action\":\"withdraw troops to nearest base\","
                       "\"effects\":{\"units_in_foreign_territory\":-1}},"
                       "{\"id\":\"withdraw:reciprocal\",\"action\":\"withdraw only if they reciprocate\"},"
                       "{\"id\":\"withdraw:refuse\",\"action\":\"refuse the demand\"}]");
    } else {
        na_dialog_route_refused++;
        return -1;
    }
    na_write_decision_deadline(&w);
    na_buf_puts(&w, "}");

    int button = -1;
    NaBuf body;
    if (!w.failed && na_http_post(llm_endpoint.c_str(), "/decide", w.data,
                                  conf.na.llm_timeout_ms, &body)) {
        char action_id[64];
        if (na_json_string(body.data, "action_id", action_id, sizeof(action_id))) {
            if (strcmp(action_id, "staple:now") == 0) {
                button = entry->button_affirm;
            } else if (strcmp(action_id, "staple:none") == 0) {
                button = entry->button_decline;
            } else if (withdrawal && strcmp(action_id, "withdraw:comply") == 0) {
                button = 0;
                // The dialog answer and native promise become visible atomically on the game
                // thread. -1 matches the directive's faction-wide metric: leave ALL foreign
                // territory, not merely the faction whose demand happened to expose it.
                na_withdraw_until = 0;
                na_withdraw_target = -1;
            } else if (withdrawal && strcmp(action_id, "withdraw:reciprocal") == 0) {
                button = 1;
            } else if (withdrawal && strcmp(action_id, "withdraw:refuse") == 0) {
                button = 2;
            }
            // Anything else is an id the action space never offered, and it stays -1.
        }
        na_buf_free(&body);
    }
    na_buf_free(&w);
    if (button >= 0) {
        na_dialog_routed++;
    } else {
        na_dialog_route_refused++;
    }
    return button;
}

/*
Route #GOVVOTE after the engine has populated its list box.

The executable's candidate-building loop visits faction ids 1..7, calls eligible(), and stores
that faction id as each row's value.  BasePop_exec_3 consequently returns the faction id, not a
zero-based row number; the stock caller passes that value straight into the council vote path
(and translates only zero to -3).  Mirroring the same eligibility predicate gives the brain the
same candidates while preserving the engine's value contract.
*/
static int na_route_council_vote(bool* brain_answered) {
    if (brain_answered) {
        *brain_answered = false;
    }
    NaBuf w;
    na_buf_init(&w);
    const int faction_id = *CurrentPlayerFaction;
    na_write_head(&w, "council.vote", "turn", faction_id);
    na_write_metrics(&w, faction_id, -1);
    na_buf_puts(&w, ",\"action_space\":[");
    bool first = true;
    for (int candidate = 1; candidate < MaxPlayerNum; candidate++) {
        if (!is_alive(candidate) || !eligible(candidate)) {
            continue;
        }
        if (!first) {
            na_buf_puts(&w, ",");
        }
        first = false;
        na_buf_printf(&w, "{\"id\":\"vote:%d\",\"action\":\"Vote for ", candidate);
        na_buf_escaped(&w, MFactions[candidate].noun_faction);
        na_buf_printf(&w, "\",\"candidate_faction_id\":%d,\"votes\":%d}",
                      candidate, council_votes(candidate));
    }
    na_buf_puts(&w, "]");
    na_write_decision_deadline(&w);
    na_buf_puts(&w, "}");

    int choice = -1;
    NaBuf body;
    if (!w.failed && na_http_post(llm_endpoint.c_str(), "/decide", w.data,
                                  conf.na.llm_timeout_ms, &body)) {
        char action_id[64];
        if (na_json_string(body.data, "action_id", action_id, sizeof(action_id))) {
            int candidate = -1;
            char tail = '\0';
            if (sscanf(action_id, "vote:%d%c", &candidate, &tail) == 1
                && candidate > 0 && candidate < MaxPlayerNum
                && is_alive(candidate) && eligible(candidate)) {
                choice = candidate;
                if (brain_answered) {
                    *brain_answered = true;
                }
            }
        }
        na_buf_free(&body);
    }
    na_buf_free(&w);
    if (choice < 0) {
        // This picker has no stock unattended answer: falling through blocks the game forever.
        // Deterministic tier: vote for ourselves when eligible, otherwise for the eligible
        // candidate with the most votes (stable tie-break: lowest faction id).
        int best_votes = -1;
        for (int candidate = 1; candidate < MaxPlayerNum; candidate++) {
            if (!is_alive(candidate) || !eligible(candidate)) {
                continue;
            }
            const int votes = council_votes(candidate);
            if (candidate == faction_id) {
                choice = candidate;
                break;
            }
            if (votes > best_votes) {
                best_votes = votes;
                choice = candidate;
            }
        }
    }
    if (choice >= 0 && brain_answered && *brain_answered) {
        na_dialog_routed++;
    } else if (choice < 0) {
        na_dialog_route_refused++;
    }
    return choice;
}

int __thiscall na_dialog_exec(BasePop* This, int a2, fp_none a3) {
    const bool matched = na_pending_dialog && (BasePop*)na_pending_dialog == This;
    const NaDialogEntry* entry = matched ? na_pending_dialog_entry : nullptr;
    na_pending_dialog = nullptr;
    na_pending_dialog_entry = nullptr;

    if (matched && entry && conf.na.dialog_route && strcmp(entry->label, "GOVVOTE") == 0) {
        bool brain_answered = false;
        const int choice = na_route_council_vote(&brain_answered);
        if (choice >= 0) {
            // The same council window redraws the tally with an OK control after the picker
            // returns.  That acknowledgement is not another decision; close it once drawn.
            na_council_close_result_ticks = 4;
            if (conf.na.dialog_observe) {
                if (brain_answered) {
                    na_observe_dialog_routed(na_pending_dialog_file,
                                             na_pending_dialog_label, choice);
                } else {
                    na_observe_dialog_auto(na_pending_dialog_file,
                                           na_pending_dialog_label, choice);
                }
            }
            return choice;
        }
    }
    if (matched && entry && conf.na.dialog_route && entry->kind == NA_DIALOG_DECISION) {
        const int choice = na_route_dialog(entry, *CurrentBaseID);
        if (choice >= 0) {
            if (conf.na.dialog_observe) {
                na_observe_dialog_routed(na_pending_dialog_file, na_pending_dialog_label, choice);
            }
            return choice;
        }
    }
    if (matched && entry && conf.na.dialog_auto && na_headless()
        && entry->kind == NA_DIALOG_NOTICE) {
        na_dialog_auto_answered++;
        if (strcmp(entry->label, "CALLSCOUNCIL") == 0) {
            // The following council screen's VOTE button only opens the real decision picker;
            // it is navigation, not an answer.  Let the caller finish drawing it, then activate
            // its button from the game thread in na_command_tick.
            na_council_open_picker_ticks = 4;
        }
        if (conf.na.dialog_observe) {
            na_observe_dialog_auto(na_pending_dialog_file, na_pending_dialog_label, 0);
        }
        return 0;
    }

    /*
    #COMM is a real three-way decision, not a notice.  In unattended play, accepting it opens
    the faction-conversation UI and merely moves the wedge to that UI's next prompt.  The table
    records Script.txt's explicit decline index, so take that bounded answer only for COMM and
    only behind the same headless + dialog_auto gates as notice dismissal.  Unknown dialogs stay
    fail-closed; interactive play and default-disabled builds still reach the engine unchanged.
    */
    if (matched && entry && conf.na.dialog_auto && na_headless()
        && strcmp(entry->label, "COMM") == 0) {
        na_dialog_auto_answered++;
        if (conf.na.dialog_observe) {
            na_observe_dialog_auto(na_pending_dialog_file, na_pending_dialog_label,
                                   entry->button_decline);
        }
        return entry->button_decline;
    }

    if (matched && conf.na.dialog_observe) {
        na_observe_dialog(na_pending_dialog_file, na_pending_dialog_label, -1);
    }
    const int choice = na_engine_dialog_exec(This, a2, a3);
    return choice;
}

int __cdecl na_popp(const char* filename, const char* label, int a3, const char* pcx_filename,
                    fp_none fn) {
    /*
    AUTO-ANSWER, and every condition here is load-bearing.

    A popp dialog in an unattended run blocks forever: the engine draws it and waits for input
    nobody will give. na_message_box already handles the Win32 path — it dismisses an MB_OK and
    exits NA_EXIT_UNANSWERABLE on anything that asks a real question. This is the same policy
    for the popp path, which that function never sees.

    ONLY IN HEADLESS. Answering a dialog while a human is sitting there would take their
    decision away, which is exactly what invariant 7 forbids. With nobody there the alternative
    is not "the human decides", it is "the run hangs" — so the invariant is not in tension here,
    it is the reason the gate is on na_headless() and not on a preference.

    ONLY NOTICES, never NA_DIALOG_DECISION. A notice reports what happened and has one
    acknowledge button; returning 0 dismisses it. A real question's button indices live in a
    game text file we do not ship, so picking one would be inventing an answer — the thing this
    adapter refuses to do everywhere else. An unrecognised dialog is not auto-answered either,
    for the same reason: the table cannot vouch for a label it does not know.

    ONLY WHEN ASKED. conf.na.dialog_auto is off by default, so an unconfigured build reaches the
    engine exactly as before.
    */
    /*
    Routing first: a dialog the brain can answer should reach the brain rather than being
    dismissed as a notice. In practice the order does not matter today — routing only applies to
    DECISION entries and auto-answer only to NOTICE — but relying on that would make the two
    features' correctness depend on the table's shape rather than on their own conditions.
    */
    if (conf.na.dialog_route) {
        const int routed = na_route_dialog(na_dialog_lookup(filename, label), *CurrentBaseID);
        if (routed >= 0) {
            if (conf.na.dialog_observe) {
                na_observe_dialog_routed(filename, label, routed);
            }
            return routed;
        }
    }
    if (conf.na.dialog_auto && na_headless()) {
        const NaDialogEntry* entry = na_dialog_lookup(filename, label);
        if (entry && entry->kind == NA_DIALOG_NOTICE) {
            na_dialog_auto_answered++;
            if (conf.na.dialog_observe) {
                // Recorded BEFORE returning, and flagged, so a run's log shows exactly which
                // dialogs were answered on its behalf rather than by the engine.
                na_observe_dialog_auto(filename, label, 0);
            }
            return 0;
        }
    }
    const int chosen = na_engine_popp(filename, label, a3, pcx_filename, fn);
    if (conf.na.dialog_observe) {
        na_observe_dialog(filename, label, chosen);
    }
    return chosen;
}

/*
The engine's real dialog choke point. Popup_start is __thiscall, so `This` arrives in ECX;
declaring the wrapper with the same ABI lets GCC preserve that contract while the trampoline
continues to the original function. This repeats na_popp's three dispositions at the lower
door, where direct engine callers and popp callers both arrive.
*/
int __thiscall na_popup_start(Popup* This, const char* filename, const char* label,
                              int a4, char* a5, int a6, GraphicWin* a7) {
    const NaDialogEntry* entry = na_dialog_lookup(filename, label);
    const int started = na_engine_popup_start(This, filename, label, a4, a5, a6, a7);
    // Popup_start INITIALISES the dialog.  BasePop_exec_3, often called after the caller adds
    // dynamic rows, is what returns the answer.  Returning a choice here leaves an uninitialised
    // modal behind and produces the blank-OK window measured by na-d1g.
    na_pending_dialog = This;
    na_pending_dialog_entry = entry;
    snprintf(na_pending_dialog_file, sizeof(na_pending_dialog_file), "%s",
             filename ? filename : "");
    snprintf(na_pending_dialog_label, sizeof(na_pending_dialog_label), "%s",
             label ? label : "");
    return started;
}

/*
THE ELIMINATED DOORS (aegis-us0fb). NetMsg_pop takes a label and has 183 call sites in this
fork, so both variants were instrumented while investigating Script.txt/#COMM.  A controlled
runtime probe then installed both hooks and counted zero across the whole reproducer while
Popup_start/BasePop_exec_3 carried COMM.  These hooks stay as observation-only coverage and as
durable proof not to repeat that search; they are not part of the COMM fix.

Prologue read out of terranx.exe and VERIFIED the same way the two above were: the extractor
was controlled by re-reading Popup_start's and popp's declared bytes from the same binary and
requiring an exact match before this one was trusted. 9 bytes, whole instructions,
`push ebp; mov ebp,esp; mov eax,fs:[0]` — byte-identical in shape to popp's.
*/
static const uint8_t NaNetMsgPopPrologue[] = {0x55, 0x8B, 0xEC, 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00};
static const int32_t NaNetMsgPopEntryAddr = 0x47A890;
/*
The SIBLING. engine.h declares TWO: the __thiscall NetMsg_pop above and this __cdecl
NetMsg_pop_2(label, filename). Hooking only the first was not enough — MEASURED: the comm modal
sat on screen with `netmsg=0` while that hook was installed and counting, which REFUTED it as
the door rather than leaving the question open. Two variants exist, so both get watched.
Prologue read with the same control-verified extractor: push ebp; mov ebp,esp;
mov eax,[ebp+0Ch]; mov ecx,[ebp+8] — 9 bytes, whole instructions.
*/
static const uint8_t NaNetMsgPop2Prologue[] = {0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x0C, 0x8B, 0x4D, 0x08};
static const int32_t NaNetMsgPop2EntryAddr = 0x50B9E0;

/*
OBSERVE ONLY, deliberately. This records that a dialog came through NetMsg_pop and does not
auto-answer or route it. The hooks make these doors measurable without changing their behavior.

Calls through FIRST, like na_popup_start, because the engine's return is the truth about what
was raised.
*/
int __thiscall na_netmsg_pop(NetMessage* This, const char* label, int delay, int a4,
                             const char* filename) {
    const int r = na_engine_netmsg_pop(This, label, delay, a4, filename);
    na_dialog_netmsg++;
    na_observe_dialog(filename, label, -1);
    return r;
}

int __cdecl na_netmsg_pop_2(const char* label, const char* filename) {
    const int r = na_engine_netmsg_pop_2(label, filename);
    na_dialog_netmsg2++;
    na_observe_dialog(filename, label, -1);
    return r;
}

static bool na_install_netmsg_pop_2_trampoline() {
    uint8_t* entry = (uint8_t*)NaNetMsgPop2EntryAddr;
    DWORD oldattr = 0, tmp = 0;
    if (!VirtualProtect(entry, sizeof(NaNetMsgPop2Prologue), PAGE_EXECUTE_READWRITE, &oldattr)) {
        return false;
    }
    if (memcmp(entry, NaNetMsgPop2Prologue, sizeof(NaNetMsgPop2Prologue)) != 0) {
        VirtualProtect(entry, sizeof(NaNetMsgPop2Prologue), oldattr, &tmp);
        return false;
    }
    uint8_t* tramp = (uint8_t*)VirtualAlloc(
        nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) {
        VirtualProtect(entry, sizeof(NaNetMsgPop2Prologue), oldattr, &tmp);
        return false;
    }
    memcpy(tramp, NaNetMsgPop2Prologue, sizeof(NaNetMsgPop2Prologue));
    tramp[sizeof(NaNetMsgPop2Prologue)] = 0xE9;
    *(int32_t*)(tramp + sizeof(NaNetMsgPop2Prologue) + 1) =
        (NaNetMsgPop2EntryAddr + (int32_t)sizeof(NaNetMsgPop2Prologue))
        - (int32_t)(tramp + sizeof(NaNetMsgPop2Prologue)) - 5;
    entry[0] = 0xE9;
    *(int32_t*)(entry + 1) = (int32_t)na_netmsg_pop_2 - NaNetMsgPop2EntryAddr - 5;
    memset(entry + 5, 0x90, sizeof(NaNetMsgPop2Prologue) - 5);
    VirtualProtect(entry, sizeof(NaNetMsgPop2Prologue), oldattr, &tmp);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(NaNetMsgPop2Prologue));
    na_engine_netmsg_pop_2 = (FNetMsg_pop_2)tramp;
    return true;
}

static bool na_install_netmsg_pop_trampoline() {
    uint8_t* entry = (uint8_t*)NaNetMsgPopEntryAddr;
    DWORD oldattr = 0, tmp = 0;
    if (!VirtualProtect(entry, sizeof(NaNetMsgPopPrologue), PAGE_EXECUTE_READWRITE, &oldattr)) {
        return false;
    }
    if (memcmp(entry, NaNetMsgPopPrologue, sizeof(NaNetMsgPopPrologue)) != 0) {
        VirtualProtect(entry, sizeof(NaNetMsgPopPrologue), oldattr, &tmp);
        return false;
    }
    uint8_t* tramp = (uint8_t*)VirtualAlloc(
        nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) {
        VirtualProtect(entry, sizeof(NaNetMsgPopPrologue), oldattr, &tmp);
        return false;
    }
    memcpy(tramp, NaNetMsgPopPrologue, sizeof(NaNetMsgPopPrologue));
    tramp[sizeof(NaNetMsgPopPrologue)] = 0xE9;
    *(int32_t*)(tramp + sizeof(NaNetMsgPopPrologue) + 1) =
        (NaNetMsgPopEntryAddr + (int32_t)sizeof(NaNetMsgPopPrologue))
        - (int32_t)(tramp + sizeof(NaNetMsgPopPrologue)) - 5;
    entry[0] = 0xE9;
    *(int32_t*)(entry + 1) = (int32_t)na_netmsg_pop - NaNetMsgPopEntryAddr - 5;
    memset(entry + 5, 0x90, sizeof(NaNetMsgPopPrologue) - 5);
    VirtualProtect(entry, sizeof(NaNetMsgPopPrologue), oldattr, &tmp);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(NaNetMsgPopPrologue));
    na_engine_netmsg_pop = (FNetMsg_pop)tramp;
    return true;
}

/*
Install the wrapper into the `popp` pointer. Idempotent: a second call is a no-op rather than
chaining the wrapper onto itself, which would double every record and, worse, recurse.

Captures whatever engine.cpp bound rather than naming the address again here. A second literal
for the same function is how the wrapper and the engine come to disagree about which one is
being wrapped.
*/
/*
The engine's popp entry point, and the nine bytes we relocate to reach it (na-4lr).

    55                push ebp
    8B EC             mov  ebp, esp
    64 A1 00 00 00 00 mov  eax, fs:[0]      <- SEH setup; 9 bytes, ends on a boundary

Five bytes is all a `jmp rel32` needs, but it may not SPLIT an instruction, and byte 5 is in
the middle of the fs-relative move. So nine is the smallest legal prologue to relocate. None of
the three is relative — there is no rip-relative addressing in 32-bit x86 and `fs:[0]` is
absolute — so copying them elsewhere and continuing at popp+9 is safe without any fixups. That
is the entire reason this is a hand-written trampoline and not a general one: a general
trampoline needs a length disassembler, and this needs a verified constant.

VERIFIED BEFORE PATCHING, in the spirit of `write_call` / `write_jump`. A build whose prologue
differs is not one these bytes describe, and guessing would corrupt the dialog path of a game
that otherwise runs.
*/
static const uint8_t NaPoppPrologue[] = {0x55, 0x8B, 0xEC, 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00};
static const int32_t NaPoppEntryAddr = 0x48C0A0;
static const uint8_t NaPopupStartPrologue[] = {
    0x55, 0x8B, 0xEC, 0x51, 0xA1, 0x0C, 0x1B, 0x69, 0x00
};
static const int32_t NaPopupStartEntryAddr = 0x406380;
static const uint8_t NaDialogExecPrologue[] = {0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x6A, 0xFF};
static const int32_t NaDialogExecEntryAddr = 0x602600;

//: Which door the dialog hook actually sits behind. Reported by `dialog-stats`, because
//: "installed" was ambiguous exactly where it mattered: the pointer swap reaches only the
//: dialogs THINKER raises, and there is no way to tell that from a log of zero dialogs.
static const char* na_popp_reach = "none";

/*
na-ywn census: the human faction's mover, counted rather than reasoned about.

Only the CURRENT PLAYER's units are counted. Every AI faction settles normally, so mixing them
in would bury the one faction the question is about under six that are fine.
*/
int na_move_enemy = 0;
int na_move_upkeep_ok = 0;
int na_move_colony = 0;
int na_move_colony_gaveup = 0;
int na_move_colony_built = 0;
int na_move_colony_pass = 0;
int na_move_colony_enroute = 0;
int na_move_colony_retarget = 0;
int na_move_colony_tobase = 0;
int na_move_colony_left_alone = 0;
int na_move_colony_unaffordable = 0;

/*
The first pod's `moves_spent` as our settle pass FINDS it, before we touch anything (na-1lj).

`move-stats` reads the value at probe time, which is after everything has run — so it cannot say
whether the allowance was already gone when we arrived, or whether our own pass spent it. Those
two want opposite fixes: one is something in the engine's turn, the other is us.
*/
int na_pod_spent_at_seam = -1;

/*
How the settle pass treats a pod that is already on its way (na-1lj).

    0  call colony_move every turn for every pod         — what the fork has always done
    1  leave a pod alone while it has somewhere to be    — issue once, let the engine walk it

An A/B, flippable at run time by the `settle-mode` command, and it exists as a switch rather
than an edit so both arms can be measured IN ONE GAME. Two runs on two maps is what this
workstream keeps mistaking for a comparison; the pod's start position, the terrain and the AI
neighbours all differ between runs, and the effect being chased is a few tiles of movement.

The hypothesis mode 1 tests: `colony_move` ISSUES orders and the engine EXECUTES them, so
re-issuing every turn may be resetting the journey — which would explain movement that is
INTERMITTENT rather than absent, the signature measured on this bead.

Mode 1 still re-plans every 8th turn, so a pod that is genuinely stuck cannot sit on a dead
order forever. That is the failure na-ywn's iter_count clearing was there to prevent, and this
must not reintroduce it.
*/
volatile int na_settle_mode = 0;

/*
Settle the human faction's colony pods, because nothing else does (na-ywn).

MEASURED, after reading the source wrong twice: `move-stats` reports `enemy_move=0` for the
human faction. `mod_enemy_move` is never called for its units at all — so `colony_move` never
runs, `defend_tile` and `iter_count` are irrelevant, and the "No Orders" on screen is simply the
engine's default for a player unit nobody has ordered. Exactly what a human at the keyboard
would see.

`manage_player_units` does not change this. It gates `thinker_move_upkeep`, which only matters
once `mod_enemy_move` has been entered — it is a "how to move" switch, not a "whether to move
at all" one. That distinction is the whole bug, and it is invisible from either function.

So an unattended run has to drive them. Deliberately NARROW, per the na-nmg ruling that
promise-keeping goes native and there is no LLM surface for founding:

  - colony pods only. Not a general player-unit AI — that is a much larger question and not
    one an unattended harness should answer by accident.
  - `colony_move`, the engine's own chooser, rather than a settling heuristic of our own. A
    ladder measuring OUR expansion policy against Thinker's would not be measuring the brain.
  - only when asked (`manage_player_units`), and only for the current player. An AI faction
    already has a mover.

Called from the between-turns seam, so a pod that could not settle this turn is asked again
next turn rather than parked forever.
*/
void na_settle_player_colonies() {
    if (!conf.manage_player_units) {
        return;
    }
    /*
    Stand down when the real unit turn is running (na-1lj), and this is not tidiness — the two
    passes FIGHT, in a way that reads as the unit turn not working.

    `mod_enemy_turn`'s inner loop breaks the moment `veh_speed - moves_spent <= 0`, so a unit
    that has already spent its allowance is never handed to `mod_enemy_veh` and never reaches
    `action()`. This pass runs FIRST on the seam and calls `colony_move`, which can consume or
    skip the pod's moves — so with both enabled the executor was being handed units it had to
    skip. Measured: `enemy_move=2` and `colony_move=1` across fifteen turns with `unit-turn 1`
    on, for a faction with several units. That is not "the executor does not work", it is "the
    executor was given nothing to do".

    An AI faction has exactly one of these: `mod_enemy_turn` decides AND executes in the same
    call, which is the whole point of the pairing. The human slot should have one too.
    */
    if (na_unit_turn_mode == 1) {
        return;
    }
    const int faction_id = *CurrentPlayerFaction;
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    bool first_pod = true;
    for (int i = *VehCount - 1; i >= 0; i--) {
        VEH* veh = &Vehs[i];
        if (veh->faction_id != faction_id || !veh->is_colony()) {
            continue;
        }
        if (first_pod) {
            na_pod_spent_at_seam = veh->moves_spent;
            first_pod = false;
        }
        /*
        THE na-1lj FIX: a destination whose FIRST STEP the pod cannot afford is not a destination.

        Measured on the `frozen-pod-seed1` fixture: `path=16` — a valid route, about six turns of
        travel — and `step=134,84 dir=5 cost=6` against `speed=3`. The pathfinder's first step
        costs double the pod's entire allowance, and movement does not accumulate across turns,
        so that step can never be taken. The pod sat on one tile for nineteen turns holding a
        perfectly valid route.

        It explains every earlier observation at once: frozen indefinitely, frozen under every
        configuration tried, unrelated to fungus / ZOC / bases / state bits, non-positional
        (it depends on the terrain of one specific tile), and why other pods travel normally —
        their first step is affordable.

        Nothing in the site search knows about step cost. `select_colony` scores destinations and
        `safe_path` checks the route is safe and unowned; neither asks whether the unit can take
        the first stride of it. So the search will happily re-pick the same site forever.

        The fix marks that site as taken — `NODE_BASE_SITE` is the mechanism `colony_move`'s own
        search already uses to skip a tile — and clears the order so the pod re-plans this turn.
        `mapnodes` is cleared every turn by `move_upkeep`, so this is a one-turn exclusion applied
        immediately before the re-plan, not a permanent ban on a tile that may be reachable later
        from somewhere else.

        Deliberately in OUR pass and not in `colony_move`: the same search runs for AI factions,
        which have working movement, and a change there would alter seven factions' behaviour to
        fix one faction's stall.
        */
        if (veh->waypoint_x[0] >= 0 && !veh->at_target()) {
            const int dir = Path_find(Paths, veh->x, veh->y, veh->waypoint_x[0],
                                      veh->waypoint_y[0], veh->unit_id, faction_id, 0, -1);
            if (dir >= 0 && dir < 8) {
                const int sx = wrap(veh->x + BaseOffsetX[dir]);
                const int sy = veh->y + BaseOffsetY[dir];
                const int cost = mod_hex_cost(veh->unit_id, faction_id, veh->x, veh->y, sx, sy, 0);
                if (cost > veh_speed(i, 0)) {
                    na_move_note(faction_id, NA_MOVE_COLONY_UNAFFORDABLE);
                    mapnodes.insert({veh->waypoint_x[0], veh->waypoint_y[0], NODE_BASE_SITE});
                    set_order_none(i);
                    veh->iter_count = 0;
                    na_move_note(faction_id, NA_MOVE_COLONY_PASS);
                    colony_move(i);
                    continue;
                }
            }
        }
        /*
        Mode 1 (na-1lj A/B): a pod that has somewhere to be and is not there yet is left alone,
        so the order it was already given can be executed instead of replaced. Re-planned every
        8th turn regardless, so a dead order cannot strand a pod forever.
        */
        if (na_settle_mode == 1 && !veh->at_target() && veh->waypoint_x[0] >= 0
        && (*CurrentTurn % 8) != 0) {
            na_move_note(faction_id, NA_MOVE_COLONY_LEFT_ALONE);
            continue;
        }
        // iter_count is colony_move's own give-up counter; clearing it each turn is what makes
        // this a retry rather than one attempt that sticks forever.
        veh->iter_count = 0;
        na_move_note(faction_id, NA_MOVE_COLONY_PASS);
        colony_move(i);
    }
}

/*
Choose production for the human faction's bases on an unattended run (na-bg4).

MEASURED, with a positive control, on ladder seed 1 (`build-stats` at turn 10):

    player=7  reset_enter=0 reset_managed=0 build_run=0 reached=0 queued=0
              ai_reset_enter=33  ai_build_run=12

`mod_base_reset` is never called for a base owned by the human faction at all — not "called and
skipped", never called. Its only per-faction caller is `mod_bases_reset`, which opens with
`if (is_human(faction_id)) return;`. So Thinker's production AI never runs for our base, the
ColonyUnit branch in `select_build_inner` is never evaluated, no colony pod is ever queued, and
the faction founds exactly one base and then stops — whatever `manage_player_bases` says.

That is what seed 1 measured from the outside: 7:1 at turn 13 and at turn 21 while every AI holds
two or three, 7:0 and eliminated at turn 123 (na-clk). The AI counters are the control: the same
instrument fires 33 and 12 times for AI factions in the same ten turns.

Same shape and same seam as `na_settle_player_colonies` above, and deliberately NOT a change to
`mod_bases_reset`'s early return: that return is correct for a human playing normally — nobody
wants the AI rewriting their build queue — and this is the unattended case, which is exactly what
`manage_player_bases` opts into. Gated on that flag, so it is a no-op for a real player.

Per-turn, because production choice is a per-turn decision and a base whose queue was fine last
turn may not be fine now.
*/
/*
Run the per-faction map/plan upkeep for the human slot (na-bg4 follow-up).

THE THIRD INSTANCE OF ONE PATTERN, and the largest. Thinker has several per-faction passes that
the engine only ever invokes for AI factions, and each one is invisible from the outside because
what it produces is an INPUT to something else rather than an action:

    mod_bases_reset      never called for a human faction -> no production is chosen
    mod_enemy_move       never called for a player unit   -> nothing moves our units
    move_upkeep(UM_Player)   reachable ONLY from inside mod_enemy_move's plr_unit branch, so for
                             the faction we drive it never runs at all

MEASURED: `move-stats` reports `upkeep_ok=0` for our faction across an entire 122-turn game and
again at turn 83 of ladder row 1. That counter sits at the veh_turn.cpp call site, so zero is
not "it ran and did nothing" — it never ran.

`move_upkeep` is what fills `mapdata` (tile safety, roads, patrol nodes) and calls
`plans_upkeep`, which builds `plans[faction_id]` — main region, naval priority, enemy ranges,
base-site scoring inputs. Everything downstream reads them: `safe_path` tests
`mapdata[..].safety`, `select_build_inner` opens with `AIPlans* p = &plans[faction_id]`,
`select_colony` scores sites against `f->base_count` and the region plans, and `colony_move`
refuses to settle on a tile whose safety it cannot vouch for.

So for our faction all of that has been running on a cleared map and a zeroed plan. That is
consistent with what ladder row 1 measured: level with the AIs at turn 21 (7:3 against 2-3) and
on 2 bases at turn 82 against 11-31, with two live colony pods that never settle and never give
up. Not proof that this is the whole cause — `colony_pass` is the counter that will say — but it
is the input every one of those decisions was missing.

`UM_Player` is not a mode invented here: `move_upkeep` refuses it for a non-human faction
(move.cpp:822) and it is the only mode that calls `plans_upkeep`. Thinker built the pass for
this exact configuration; nothing ever called it.

Gated on `manage_player_units`, which is the same condition `thinker_move_upkeep` applies to a
human faction, so an unattended run opts in and a real player is untouched.
*/
/*
Run the human faction's UNIT TURN (na-1lj). Off by default; `unit-turn 1` switches it on.

FIFTH instance of the pattern this workstream keeps finding, and the top-level one.
`mod_enemy_turn(faction_id)` IS the per-faction unit turn: it walks the faction's units in ten
priority passes and calls `mod_enemy_veh` on each, in a loop, while the unit still has moves.
`mod_enemy_veh` is where execution lives — it calls `mod_enemy_move` for the DECISION and then
`action(veh_id)` to CARRY IT OUT, falling back to `veh_skip`.

The engine calls it for AI factions only. Nothing runs it for the human slot, so for the faction
we drive there is no unit turn at all: `na_settle_player_colonies` was a hand-rolled substitute
that covered colony pods and only the decision half. That is exactly what na-1lj measured — a
pod with a stable waypoint three tiles away, on the same land region, not in a base, not held to
defend, iter_count 0, full movement budget, frozen for 23 turns. The order was issued every turn
and never executed, because `action()` was never called.

FOUR hypotheses died before this one, each by measurement, each recorded on the bead: a
destination on another landmass (`reg`==`wpreg`), our own driver's SPACE skip (`--no-space`, no
change), the movement budget (`speed=3`, and it covers three tiles when it does move), and our
own per-turn re-issue resetting the journey (`settle-mode` A/B in one game, no change). So this
one ships behind a switch and gets measured the same way, rather than being believed because it
is the fifth and most plausible.

Gated on `manage_player_units` — the flag whose whole meaning is "Thinker manages my units" —
so a real player is untouched and an unattended run opts in.
*/
volatile int na_unit_turn_mode = 0;

void na_run_player_unit_turn() {
    if (!conf.manage_player_units || na_unit_turn_mode != 1) {
        return;
    }
    const int faction_id = *CurrentPlayerFaction;
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    mod_enemy_turn(faction_id);
}

void na_upkeep_player() {
    if (!conf.manage_player_units) {
        return;
    }
    const int faction_id = *CurrentPlayerFaction;
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    move_upkeep(faction_id, UM_Player);
    na_move_note(faction_id, NA_MOVE_UPKEEP_OK);
}

void na_manage_player_bases() {
    if (!conf.manage_player_bases) {
        return;
    }
    const int faction_id = *CurrentPlayerFaction;
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    for (int i = 0; i < *BaseCount; i++) {
        if (Bases[i].faction_id != faction_id) {
            continue;
        }
        mod_base_reset(i, 0);
    }
}

volatile int na_withdraw_target = 0;
volatile int na_withdraw_until = 0;
int na_withdraw_seen = 0;
int na_withdraw_moved = 0;
int na_withdraw_no_base = 0;

//: Is this faction's promise in force, and does it cover `owner`'s land? (na-nmg)
bool na_withdraw_binds(int faction_id, int owner) {
    const int target = na_withdraw_target;
    if (target == 0 || faction_id != *CurrentPlayerFaction) {
        return false;
    }
    if (na_withdraw_until > 0 && *CurrentTurn > na_withdraw_until) {
        return false;
    }
    if (owner < 0 || owner == faction_id) {
        return false;
    }
    return target < 0 || target == owner;
}

/*
The eviction half: route our units off promised land, toward the nearest base of ours.

Uses `whose_territory(faction_id, x, y, 0, 0)` — the SAME call `na_write_metrics` uses for
`units_in_foreign_territory`, not an equivalent-looking one. If enforcement and the metric
disagreed about which tiles count, the promise could be kept perfectly and read as broken, or
the reverse, and nothing would say which. One predicate, one meaning.

That also inherits the metric's fog rule for free: `whose_territory` returns -1 for an owner we
have no commlink with, so we never march units home from the land of a faction we have not met.

On the NA seam and not in `mod_enemy_move`, which is where my own feasibility note put it and
was wrong: na-ywn measured `enemy_move=0` for the player faction — the engine never calls
`mod_enemy_move` for a player unit at all — and the faction this enforces for IS the player slot.
The chokepoint that exists for AI factions does not exist for us.

`set_move_to` each turn rather than once: a unit's orders can be cleared by the engine, and a
promise that stopped being enforced the turn after it was made is the failure this bead is about.
*/
void na_withdraw_player_units() {
    if (na_withdraw_target == 0) {
        return;
    }
    const int faction_id = *CurrentPlayerFaction;
    if (faction_id <= 0 || faction_id >= MaxPlayerNum) {
        return;
    }
    if (na_withdraw_until > 0 && *CurrentTurn > na_withdraw_until) {
        na_withdraw_target = 0;   // expired: stop enforcing rather than enforce forever
        return;
    }
    for (int i = 0; i < *VehCount; i++) {
        VEH* veh = &Vehs[i];
        if (veh->faction_id != faction_id) {
            continue;
        }
        const int owner = whose_territory(faction_id, veh->x, veh->y, 0, 0);
        if (!na_withdraw_binds(faction_id, owner)) {
            continue;
        }
        na_withdraw_seen++;
        const int base_id = base_find_3(veh->x, veh->y, faction_id, -1, -1, -1);
        if (base_id < 0) {
            /*
            Counted, never silent. "No unit was on foreign land" and "a unit was and had nowhere
            to go" are different facts, and only the first means the promise is being kept. A
            withdrawal that cannot find a base is a promise we are failing to keep for a reason
            the brain should eventually be told.
            */
            na_withdraw_no_base++;
            continue;
        }
        set_move_to(i, Bases[base_id].x, Bases[base_id].y);
        na_withdraw_moved++;
    }
}

int na_pod_build_run = 0;
int na_pod_reset_enter = 0;
int na_pod_reset_enter_ai = 0;
int na_pod_build_run_ai = 0;
int na_pod_reset_managed = 0;
int na_pod_reached = 0;
int na_pod_no_expand = 0;
int na_pod_cap = 0;
int na_pod_no_gov = 0;
int na_pod_no_site = 0;
int na_pod_queued = 0;
int na_pod_gov_last = -1;

void na_pod_note(int faction_id, int what) {
    if (faction_id != *CurrentPlayerFaction) {
        /*
        THE POSITIVE CONTROL. Every other counter here is scoped to our faction, so a row of
        zeros has two readings — "this never happens for us" and "this instrument never fires at
        all" — and only one of them is a finding. Counting the same two entry points for the AI
        factions tells the two apart on the same line.
        */
        if (what == NA_POD_RESET_ENTER) {
            na_pod_reset_enter_ai++;
        } else if (what == NA_POD_BUILD_RUN) {
            na_pod_build_run_ai++;
        }
        return;
    }
    switch (what) {
        case NA_POD_BUILD_RUN: na_pod_build_run++; break;
        case NA_POD_RESET_ENTER: na_pod_reset_enter++; break;
        case NA_POD_RESET_MANAGED: na_pod_reset_managed++; break;
        case NA_POD_REACHED: na_pod_reached++; break;
        case NA_POD_NO_EXPAND: na_pod_no_expand++; break;
        case NA_POD_CAP: na_pod_cap++; break;
        case NA_POD_NO_GOV: na_pod_no_gov++; break;
        case NA_POD_NO_SITE: na_pod_no_site++; break;
        case NA_POD_QUEUED: na_pod_queued++; break;
        default: break;
    }
}

void na_pod_note_gov(int faction_id, int gov) {
    if (faction_id == *CurrentPlayerFaction) {
        na_pod_gov_last = gov;
    }
}

void na_move_note(int faction_id, int what) {
    if (faction_id != *CurrentPlayerFaction) {
        return;
    }
    switch (what) {
        case NA_MOVE_ENEMY: na_move_enemy++; break;
        case NA_MOVE_UPKEEP_OK: na_move_upkeep_ok++; break;
        case NA_MOVE_COLONY: na_move_colony++; break;
        case NA_MOVE_COLONY_GAVEUP: na_move_colony_gaveup++; break;
        case NA_MOVE_COLONY_BUILT: na_move_colony_built++; break;
        case NA_MOVE_COLONY_PASS: na_move_colony_pass++; break;
        case NA_MOVE_COLONY_ENROUTE: na_move_colony_enroute++; break;
        case NA_MOVE_COLONY_RETARGET: na_move_colony_retarget++; break;
        case NA_MOVE_COLONY_TOBASE: na_move_colony_tobase++; break;
        case NA_MOVE_COLONY_LEFT_ALONE: na_move_colony_left_alone++; break;
        case NA_MOVE_COLONY_UNAFFORDABLE: na_move_colony_unaffordable++; break;
        default: break;
    }
}

//: Ocean coverage for a -na-new-game map. 1 is balanced land/ocean; see na_new_game_ocean().
int na_new_game_ocean_value = 1;

/*
Patch popp's entry point so EVERY caller reaches the hook — the engine's own included.

The pointer swap this replaces was correct and reached about a fiftieth of the problem.
`engine.cpp` binds `popp` to 0x48C0A0 and the fork calls through that pointer, so replacing it
catches every call the FORK makes. The engine calls the function directly: measured on the
shipped binary, after applying Scient's patch table, **194 direct call sites** in .text that the
pointer never sees. Those are the council votes, the diplomacy offers and the random events —
the surfaces na-4lr is actually after.

Patching the entry point costs no call-site addresses at all, which is what made this look
impossible: the bead records the remaining criterion as needing every site's address, hence a
copy of terranx.exe the repo deliberately does not have. It needs neither. One address, already
in `engine.cpp`, and nine bytes verified against the binary.

Returns false rather than failing hard, so a build whose prologue does not match degrades to the
pointer swap — today's behaviour — instead of losing dialog observation altogether.
*/
static bool na_install_popp_trampoline() {
    uint8_t* entry = (uint8_t*)NaPoppEntryAddr;
    DWORD oldattr = 0, tmp = 0;

    // Its own VirtualProtect rather than relying on patch_setup's: this runs BEFORE that call
    // (see the comment at its call site), and a hook whose correctness depends on where in a
    // 300-line function it is invoked from is a trap for whoever moves it next.
    if (!VirtualProtect(entry, sizeof(NaPoppPrologue), PAGE_EXECUTE_READWRITE, &oldattr)) {
        return false;
    }
    if (memcmp(entry, NaPoppPrologue, sizeof(NaPoppPrologue)) != 0) {
        VirtualProtect(entry, sizeof(NaPoppPrologue), oldattr, &tmp);
        return false;
    }
    uint8_t* tramp = (uint8_t*)VirtualAlloc(
        nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) {
        VirtualProtect(entry, sizeof(NaPoppPrologue), oldattr, &tmp);
        return false;
    }
    // The relocated prologue, then back to the instruction after it.
    memcpy(tramp, NaPoppPrologue, sizeof(NaPoppPrologue));
    tramp[sizeof(NaPoppPrologue)] = 0xE9;
    *(int32_t*)(tramp + sizeof(NaPoppPrologue) + 1) =
        (NaPoppEntryAddr + (int32_t)sizeof(NaPoppPrologue))
        - (int32_t)(tramp + sizeof(NaPoppPrologue)) - 5;

    // And the entry point itself. The four bytes past the jump are dead — nothing branches into
    // the middle of a prologue — but they are nopped rather than left as the tail of an
    // instruction that no longer starts here, so a disassembly of this address reads honestly.
    entry[0] = 0xE9;
    *(int32_t*)(entry + 1) = (int32_t)na_popp - NaPoppEntryAddr - 5;
    memset(entry + 5, 0x90, sizeof(NaPoppPrologue) - 5);

    VirtualProtect(entry, sizeof(NaPoppPrologue), oldattr, &tmp);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(NaPoppPrologue));

    na_engine_popp = (Fpopp)tramp;
    return true;
}

static bool na_install_popup_start_trampoline() {
    uint8_t* entry = (uint8_t*)NaPopupStartEntryAddr;
    DWORD oldattr = 0, tmp = 0;
    if (!VirtualProtect(entry, sizeof(NaPopupStartPrologue), PAGE_EXECUTE_READWRITE, &oldattr)) {
        return false;
    }
    if (memcmp(entry, NaPopupStartPrologue, sizeof(NaPopupStartPrologue)) != 0) {
        VirtualProtect(entry, sizeof(NaPopupStartPrologue), oldattr, &tmp);
        return false;
    }
    uint8_t* tramp = (uint8_t*)VirtualAlloc(
        nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) {
        VirtualProtect(entry, sizeof(NaPopupStartPrologue), oldattr, &tmp);
        return false;
    }
    memcpy(tramp, NaPopupStartPrologue, sizeof(NaPopupStartPrologue));
    tramp[sizeof(NaPopupStartPrologue)] = 0xE9;
    *(int32_t*)(tramp + sizeof(NaPopupStartPrologue) + 1) =
        (NaPopupStartEntryAddr + (int32_t)sizeof(NaPopupStartPrologue))
        - (int32_t)(tramp + sizeof(NaPopupStartPrologue)) - 5;
    entry[0] = 0xE9;
    *(int32_t*)(entry + 1) = (int32_t)na_popup_start - NaPopupStartEntryAddr - 5;
    memset(entry + 5, 0x90, sizeof(NaPopupStartPrologue) - 5);
    VirtualProtect(entry, sizeof(NaPopupStartPrologue), oldattr, &tmp);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(NaPopupStartPrologue));
    na_engine_popup_start = (FPopup_start)tramp;
    return true;
}

static bool na_install_dialog_exec_trampoline() {
    uint8_t* entry = (uint8_t*)NaDialogExecEntryAddr;
    DWORD oldattr = 0, tmp = 0;
    if (!VirtualProtect(entry, sizeof(NaDialogExecPrologue), PAGE_EXECUTE_READWRITE, &oldattr)) {
        return false;
    }
    if (memcmp(entry, NaDialogExecPrologue, sizeof(NaDialogExecPrologue)) != 0) {
        VirtualProtect(entry, sizeof(NaDialogExecPrologue), oldattr, &tmp);
        return false;
    }
    uint8_t* tramp = (uint8_t*)VirtualAlloc(
        nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) {
        VirtualProtect(entry, sizeof(NaDialogExecPrologue), oldattr, &tmp);
        return false;
    }
    memcpy(tramp, NaDialogExecPrologue, sizeof(NaDialogExecPrologue));
    tramp[sizeof(NaDialogExecPrologue)] = 0xE9;
    *(int32_t*)(tramp + sizeof(NaDialogExecPrologue) + 1) =
        (NaDialogExecEntryAddr + (int32_t)sizeof(NaDialogExecPrologue))
        - (int32_t)(tramp + sizeof(NaDialogExecPrologue)) - 5;
    entry[0] = 0xE9;
    *(int32_t*)(entry + 1) = (int32_t)na_dialog_exec - NaDialogExecEntryAddr - 5;
    memset(entry + 5, 0x90, sizeof(NaDialogExecPrologue) - 5);
    VirtualProtect(entry, sizeof(NaDialogExecPrologue), oldattr, &tmp);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(NaDialogExecPrologue));
    na_engine_dialog_exec = (FBasePop_exec_3)tramp;
    return true;
}

void na_install_dialog_hook() {
    if (na_engine_popp) {
        return;
    }
    // Independent of which popp door wins below: NetMsg_pop is a DIFFERENT subsystem, so it is
    // not a fallback for the others and the others are not a fallback for it.
    if (conf.na.dialog_netmsg_hook && !na_engine_netmsg_pop) {
        na_install_netmsg_pop_trampoline();
        na_install_netmsg_pop_2_trampoline();
    }
    if (conf.na.dialog_entry_hook && na_install_popup_start_trampoline()
        && na_install_dialog_exec_trampoline()) {
        /*
        The `popp` POINTER IS DELIBERATELY LEFT ALONE. Every caller now arrives through the
        entry point, so swapping the pointer as well would send the fork's own calls through
        na_popp twice — once via the pointer and once via the entry — double-counting every
        dialog it raises and running auto-answer and routing on it twice.
        */
        na_engine_popp = popp; // installed sentinel; leave the pointer untouched to avoid doubles.
        na_popp_reach = "popup_start";
        return;
    }
    // A changed Popup_start prologue must not make observation disappear. The older popp entry
    // hook still reaches every popp caller and is a stronger fallback than the pointer alone.
    if (conf.na.dialog_entry_hook && na_install_popp_trampoline()) {
        na_popp_reach = "popp_entry_fallback";
        return;
    }
    na_engine_popp = popp;
    popp = na_popp;
    na_popp_reach = "pointer";
}

static bool na_is_order_line(const char* line) {
    return strncmp(line, "move ", 5) == 0 || strncmp(line, "skip ", 5) == 0
        || strncmp(line, "build ", 6) == 0;
}

void na_command_tick(void* hwnd_raw) {
    HWND hwnd = (HWND)hwnd_raw;
    static DWORD last_poll = 0;

    if (na_council_open_picker_ticks > 0 && --na_council_open_picker_ticks == 0) {
        // CouncWindow::button_action(4) is the VOTE control measured at 0x424870's switch:
        // argument 4 enters the GOVVOTE branch at 0x424951.  It runs here because command_tick
        // is on the game thread; calling a window method from the harness thread would race UI
        // state and recreate the very modal hang this removes.
        typedef void (__thiscall *FCouncilVoteButton)(CouncWindow*, int);
        ((FCouncilVoteButton)0x424870)(CouncWin, 4);
    }
    if (na_council_close_result_ticks > 0 && --na_council_close_result_ticks == 0) {
        typedef void (__thiscall *FCouncilResultButton)(CouncWindow*, int);
        ((FCouncilResultButton)0x424870)(CouncWin, 5);
    }

    /*
    The window procedure runs on every message — thousands per second while the game
    is animating. Statting a file that often is real overhead for no benefit, so poll
    at 4Hz, which is far faster than any human or agent needs.
    */
    DWORD now = GetTickCount();
    if (now - last_poll < 250) {
        return;
    }
    last_poll = now;

    FILE* fp = fopen(NA_CMD_PATH, "rt");
    if (!fp) {
        return;
    }
    char line[1024] = {};
    if (!fgets(line, sizeof(line)-1, fp)) {
        line[0] = '\0';
    }
    /*
    A BATCH of orders, read while the file is still open.

    Only order verbs batch. Everything else on this channel (shot, click, key, load, enter,
    audit, observe) stays strictly one-per-file: those are operator commands where a second line
    is far more likely to be a mistake than an intent, and several of them move the game in ways
    that should not run unattended in a group.

    Read here rather than in a second open because the file is REMOVED below — reopening it
    would be a race against our own cleanup.
    */
    char batch[NA_ORDER_BATCH_MAX][256];
    int batched = 0;
    int dropped = 0;
    {
        char trimmed[1024];
        snprintf(trimmed, sizeof(trimmed), "%s", line);
        for (int i = (int)strlen(trimmed) - 1; i >= 0; i--) {
            if (trimmed[i] == '\n' || trimmed[i] == '\r' || trimmed[i] == ' ' || trimmed[i] == '\t') {
                trimmed[i] = '\0';
            } else {
                break;
            }
        }
        if (na_is_order_line(trimmed)) {
            snprintf(batch[batched++], sizeof(batch[0]), "%s", trimmed);
            char more[256];
            while (fgets(more, sizeof(more) - 1, fp)) {
                for (int i = (int)strlen(more) - 1; i >= 0; i--) {
                    if (more[i] == '\n' || more[i] == '\r' || more[i] == ' ' || more[i] == '\t') {
                        more[i] = '\0';
                    } else {
                        break;
                    }
                }
                if (!more[0]) {
                    continue;
                }
                if (batched >= NA_ORDER_BATCH_MAX) {
                    dropped++;
                    continue;
                }
                snprintf(batch[batched++], sizeof(batch[0]), "%s", more);
            }
        }
    }
    fclose(fp);

    // Consume the command before acting on it. If handling crashes the game, the
    // command must not re-run on the next launch and crash it again.
    remove(NA_CMD_PATH);

    // Trim trailing newline and whitespace.
    for (int i = (int)strlen(line) - 1; i >= 0; i--) {
        if (line[i] == '\n' || line[i] == '\r' || line[i] == ' ' || line[i] == '\t') {
            line[i] = '\0';
        } else {
            break;
        }
    }
    if (!line[0]) {
        return;
    }

    // "shot" or "shot <path>"
    if (strncmp(line, "shot", 4) == 0) {
        const char* path = "na-screen.bmp";
        if (line[4] == ' ' && line[5]) {
            path = line + 5;
        }
        bool ok = na_capture_bmp(hwnd, path);
        na_cmd_result("shot", path, ok);
        return;
    }

    /*
    "click <x> <y>" — client-relative, posted straight to our own window.

    This is the in-process counterpart to the external click that did not work.
    External injection has to guess which X window owns the coordinate space, and
    under a Wine virtual desktop it guesses wrong. Here the handle comes from the
    window procedure itself and the coordinates are client-relative, so there is
    nothing left to guess.

    PostMessage rather than SendMessage: we are *inside* the window procedure, and
    a synchronous send would re-enter it. Posting queues the click for the normal
    pump, which is also how a real click arrives.
    */
    if (strncmp(line, "click ", 6) == 0) {
        int x = 0, y = 0;
        if (sscanf(line + 6, "%d %d", &x, &y) == 2) {
            LPARAM pos = MAKELPARAM(x, y);
            PostMessageA(hwnd, WM_MOUSEMOVE, 0, pos);
            PostMessageA(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pos);
            PostMessageA(hwnd, WM_LBUTTONUP, 0, pos);
            char detail[64];
            snprintf(detail, sizeof(detail), "%d,%d", x, y);
            na_cmd_result("click", detail, true);
        } else {
            na_cmd_result("click", "expected: click <x> <y>", false);
        }
        return;
    }

    /*
    "key <vk>" — a virtual-key press, by numeric VK code. Menus in this engine
    respond to the keyboard, and a keystroke needs no coordinates at all, which
    makes it far more robust than clicking if it works.
    */
    if (strncmp(line, "key ", 4) == 0) {
        int vk = 0;
        if (sscanf(line + 4, "%d", &vk) == 1 && vk > 0) {
            PostMessageA(hwnd, WM_KEYDOWN, (WPARAM)vk, 0);
            PostMessageA(hwnd, WM_KEYUP, (WPARAM)vk, 0);
            char detail[64];
            snprintf(detail, sizeof(detail), "vk=%d", vk);
            na_cmd_result("key", detail, true);
        } else {
            na_cmd_result("key", "expected: key <vk-code>", false);
        }
        return;
    }

    // "load <path>" — run the autoload loader on demand, so a save can be loaded
    // without restarting the process.
    if (strncmp(line, "load ", 5) == 0) {
        char path[1024] = {};
        snprintf(path, sizeof(path), "%s", line + 5);
        int status = mod_load_daemon(path, 1);
        char detail[128];
        snprintf(detail, sizeof(detail), "status=%d", status);
        na_cmd_result("load", detail, status == SAVE_LOAD_VALID);
        return;
    }

    // "enter <a> <b>" — call the transition at 0x58F450. Result reports GameHalted
    // afterwards, which is the whole signal: 0 means we are in a session.
    if (strncmp(line, "enter", 5) == 0) {
        int a = 1, b = 0;
        sscanf(line + 5, "%d %d", &a, &b);
        int rc = na_enter_game(a, b);
        char detail[128];
        snprintf(detail, sizeof(detail), "args=%d,%d rc=%d halted_after=%d",
                 a, b, rc, *GameHalted);
        na_cmd_result("enter", detail, *GameHalted == 0);
        return;
    }

    /*
    "audit <faction_id>" — check every offered option against the gate that would apply it.

    The divergence check (na_verify_base_production) is reactive: it notices after a choice was
    dropped, in a real game, once. This is the proactive half — walk the whole action space now
    and find the options that WOULD be refused, before a decision rides on one.

    Deliberately does not apply anything. Attempting each option would spend credits, retarget
    research and hurry production, so an audit would cost more than the bug it was looking for;
    and it would only ever test the option the engine happened to accept first. Every check here
    is a predicate, so the audit is free and total rather than expensive and partial.

    What it actually tests is the PIPELINE, not one predicate against itself. For three surfaces
    the action space and the apply gate call the same engine function, so comparing them is a
    tautology — but the id makes a round trip in between, formatted into a string by the emitter
    and read back by the parser, and those are separate code. An emitter that writes
    "facility:%d" where the parser negates, an off-by-one in a bound, a range the parser rejects:
    all of that lives between two identical predicates and none of it shows up in either.

    faction.se is the one where the predicates genuinely differ. The action space hand-rolls
    three exclusions — the model already in force, an unresearched prerequisite, the faction's
    forbidden value — while the apply gate binds on society_avail. game-surface.md says those
    "are supposed to agree", which is an assumption, and this is the only thing that checks it.
    Both directions matter and mean different things: offered-but-refused is an illegal move
    waiting to happen, refused-but-offered is a legal option being hidden from the brain.
    */
    /*
    ORDER VERBS — the agent acting on its own initiative, rather than answering when asked.

    Everything else the brain does arrives through the decision hook: the engine reaches a base,
    calls us, and blocks until we answer. That hook can only ever offer the one thing it is
    asking about, in the order the engine happens to walk its bases.

    A human player is not so constrained. They select the former they care about and order it,
    without waiting for the activation cycle to reach it — which is what makes a DEPENDENT move
    possible, because the move whose sense depends on another unit having already moved can
    simply be ordered second. These verbs give an agent the same affordance. See
    docs/turn-scoped-play.md ("two doors") in the NeuralAmplifier repo.

    They live on the command channel, not the decision hook, and that placement is the whole
    design: this tick runs from the window procedure, and the decision wait deliberately does
    not dispatch messages (dispatching re-enters the engine from inside a decision hook and
    corrupts turns). So an order can never run while a decision is outstanding. That mutual
    exclusion is a property the code already had, for an unrelated reason — na_order_gate does
    not re-establish it and must not be read as though it does.

    THE ENGINE STAYS AUTHORITATIVE. Each verb is a thin wrapper over the same function Thinker
    itself calls, and the legality question is asked of the engine (na_item_is_legal,
    set_move_to's own return) rather than of our opinion of the rules. A wrapper that reimplemented
    a validator would be the one place here capable of corrupting a game.
    */
    if (batched > 0) {
        if (batched == 1 && dropped == 0) {
            // One order: keep the original single-object result, so a caller written against
            // the pre-batch channel is unaffected.
            char verb[32];
            char why[160];
            const bool ok = na_order_exec(batch[0], verb, sizeof(verb), why, sizeof(why));
            na_cmd_result(verb, why, ok);
        } else {
            na_order_batch(batch, batched, dropped);
        }
        return;
    }

    if (strncmp(line, "audit ", 6) == 0) {
        int fid = -1;
        if (sscanf(line + 6, "%d", &fid) != 1 || fid <= 0 || fid >= MaxPlayerNum) {
            na_cmd_result("audit", "expected: audit <faction_id>", false);
            return;
        }
        const int bad = na_audit(fid);
        char detail[160];
        snprintf(detail, sizeof(detail), "faction=%d mismatches=%d (see %s)",
                 fid, bad, NA_LOG_PATH);
        na_cmd_result("audit", detail, bad == 0);
        return;
    }

    /*
    "observe <base_id>" — emit a base.production observation for one base without making
    a decision.

    A test hook, and deliberately side-effect free: it calls only the serializer, not
    mod_base_build, so it exercises the action-space enumeration and base-state block
    against a live game without perturbing production, minerals or the governor.

    It exists because in-game mouse and keyboard input do NOT reach the engine through
    posted messages - the startup screen and dialogs accept them, the map UI does not, it
    reads DirectInput. So there is no way to end a turn from outside, and waiting for
    natural turn upkeep is not a usable test loop.
    */
    if (strncmp(line, "observe ", 8) == 0) {
        int base_id = -1;
        if (sscanf(line + 8, "%d", &base_id) == 1
        && base_id >= 0 && base_id < *BaseCount) {
            na_observe_base_production(base_id, Bases[base_id].item(), 0);
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d of %d", base_id, *BaseCount);
            na_cmd_result("observe", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe", detail, false);
        }
        return;
    }

    /*
    "observe-tech <faction_id>" — the faction.tech probe.

    Same contract as "observe": serialiser only, no decision, no side effects. Needed
    because tech selection fires once every five to ten turns, so waiting for it naturally
    is not a test loop. Passes the faction's CURRENT research target as native_choice, which
    is what the deterministic tier last picked.
    */
    if (strncmp(line, "observe-tech ", 13) == 0) {
        int fid = -1;
        if (sscanf(line + 13, "%d", &fid) == 1 && fid > 0 && fid < MaxPlayerNum) {
            na_observe_faction_tech(fid, Factions[fid].tech_research_id);
            char detail[96];
            snprintf(detail, sizeof(detail), "faction_id=%d", fid);
            na_cmd_result("observe-tech", detail, true);
        } else {
            na_cmd_result("observe-tech", "need 0 < faction_id < 8", false);
        }
        return;
    }

    // "observe-se <faction_id>" — the faction.se probe. Serialiser only; reports the
    // current settings and a "no change" native choice, since no decision is being made.
    if (strncmp(line, "observe-se ", 11) == 0) {
        int fid = -1;
        if (sscanf(line + 11, "%d", &fid) == 1 && fid > 0 && fid < MaxPlayerNum) {
            na_observe_faction_se(fid, -1, -1, 0);
            char detail[96];
            snprintf(detail, sizeof(detail), "faction_id=%d", fid);
            na_cmd_result("observe-se", detail, true);
        } else {
            na_cmd_result("observe-se", "need 0 < faction_id < 8", false);
        }
        return;
    }

    // Side-effect-free unit.odp_attack probe: choose and serialise, never fire.
    if (strncmp(line, "observe-odp-attack ", 19) == 0) {
        int fid = -1;
        if (sscanf(line + 19, "%d", &fid) == 1 && fid > 0 && fid < MaxPlayerNum) {
            na_probe_unit_odp_attack(fid);
            char detail[96];
            snprintf(detail, sizeof(detail), "faction_id=%d", fid);
            na_cmd_result("observe-odp-attack", detail, true);
        } else {
            na_cmd_result("observe-odp-attack", "need 0 < faction_id < 8", false);
        }
        return;
    }

    // Price and answer a technology offer without opening diplomacy or transferring anything.
    if (strncmp(line, "observe-tech-trade ", 19) == 0) {
        int buyer = -1;
        int seller = -1;
        int tech_id = -1;
        int high_price = 0;
        if (sscanf(line + 19, "%d %d %d %d", &buyer, &seller, &tech_id, &high_price) == 4
        && buyer > 0 && buyer < MaxPlayerNum && seller > 0 && seller < MaxPlayerNum
        && buyer != seller && tech_id >= 0 && tech_id < MaxTechnologyNum) {
            na_probe_diplo_tech_trade(buyer, seller, tech_id, high_price);
            char detail[96];
            snprintf(detail, sizeof(detail), "buyer=%d seller=%d tech=%d", buyer, seller, tech_id);
            na_cmd_result("observe-tech-trade", detail, true);
        } else {
            na_cmd_result("observe-tech-trade", "need buyer seller tech_id high_price", false);
        }
        return;
    }

    // Compute offered loan terms and repayment capacity without creating debt.
    if (strncmp(line, "observe-energy-loan ", 20) == 0) {
        int borrower = -1;
        int lender = -1;
        if (sscanf(line + 20, "%d %d", &borrower, &lender) == 2
        && borrower > 0 && borrower < MaxPlayerNum && lender > 0 && lender < MaxPlayerNum
        && borrower != lender) {
            na_probe_diplo_energy_loan(borrower, lender);
            char detail[96];
            snprintf(detail, sizeof(detail), "borrower=%d lender=%d", borrower, lender);
            na_cmd_result("observe-energy-loan", detail, true);
        } else {
            na_cmd_result("observe-energy-loan", "need borrower lender", false);
        }
        return;
    }

    // Value a requested base and answer without transferring ownership or credits.
    if (strncmp(line, "observe-base-swap ", 18) == 0) {
        int buyer = -1;
        int seller = -1;
        int base_id = -1;
        if (sscanf(line + 18, "%d %d %d", &buyer, &seller, &base_id) == 3
        && buyer > 0 && buyer < MaxPlayerNum && seller > 0 && seller < MaxPlayerNum
        && buyer != seller && base_id >= 0 && base_id < *BaseCount
        && Bases[base_id].faction_id == seller) {
            na_probe_diplo_base_swap(buyer, seller, base_id);
            char detail[96];
            snprintf(detail, sizeof(detail), "buyer=%d seller=%d base=%d", buyer, seller, base_id);
            na_cmd_result("observe-base-swap", detail, true);
        } else {
            na_cmd_result("observe-base-swap", "need buyer seller base_id", false);
        }
        return;
    }

    /*
    "apply <base_id> <action_id>" — set a base's production to a chosen action.

    This is the act half of the loop, and it is what lets an agent outside the process be
    the brain: observe, decide, apply. No orchestrator and no transport required.

    action_id uses the same encoding the observation emits, "unit:<proto>" or
    "facility:<id>", so a decision can be copied straight back from a world view without
    translation.

    The choice is VALIDATED against the engine's own availability tests before being
    applied, not merely parsed. That is the same guarantee the contract makes: an order can
    only name something the engine actually offered, so an illegal order is impossible
    rather than unlikely. A rejected action leaves production untouched and says why.
    */
    if (strncmp(line, "apply ", 6) == 0) {
        if (!na_operator_gate("apply")) {
            return;
        }
        int base_id = -1;
        char kind[32] = {};
        int id = -1;
        if (sscanf(line + 6, "%d %31[^:]:%d", &base_id, kind, &id) != 3
        || base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
            na_cmd_result("apply", "expected: apply <base_id> unit:<n>|facility:<n>", false);
            return;
        }
        // The base's OWNER, never a faction the caller names: a seat cannot set production in
        // a base it does not own, and cannot act outside its own turn.
        const int fid = Bases[base_id].faction_id;
        if (!na_apply_gate("apply", fid)) {
            return;
        }
        int item = 99999;
        if (strcmp(kind, "unit") == 0) {
            if (id < 0 || id >= MaxProtoNum
            || !veh_avail(id, fid, base_id) || !can_build_unit(base_id, id)) {
                na_cmd_result("apply", "unit not available for this base", false);
                return;
            }
            item = id;              // item >= 0 encodes a unit prototype
        } else if (strcmp(kind, "facility") == 0) {
            if (id < 1 || id > SP_ID_Last
            || !facility_avail((FacilityId)id, fid, base_id, 0) || !can_build(base_id, id)) {
                na_cmd_result("apply", "facility not available for this base", false);
                return;
            }
            item = -id;             // item < 0 encodes a facility
        } else {
            na_cmd_result("apply", "kind must be unit or facility", false);
            return;
        }

        mod_base_change(base_id, item);
        char detail[160];
        snprintf(detail, sizeof(detail), "base=%d item=%d now=%s",
                 base_id, item, prod_name(Bases[base_id].item()));
        na_cmd_result("apply", detail, true);

        // Record the applied decision so the log shows the LLM tier acting, not just watching.
        FILE* lf = na_log_open();
        if (lf) {
            fprintf(lf, "{\"surface_id\":\"base.production\",\"engine\":\"thinker\"");
            fprintf(lf, ",\"turn\":%d,\"base_id\":%d", *CurrentTurn, base_id);
            fputs(",\"base\":\"", lf);
            na_write_escaped(lf, Bases[base_id].name);
            fprintf(lf, "\",\"chosen\":\"%s:%d\"", kind, id);
            fputs(",\"chosen_name\":\"", lf);
            na_write_escaped(lf, prod_name(item));
            fputs("\",\"tier\":\"llm\",\"applied\":\"llm\"}\n", lf);
            fflush(lf);
        }
        return;
    }

    /*
    "apply-tech <faction_id> <tech_id>" — set the faction's research target.

    Validated with tech_avail, which is the same test the observation's action space is built
    from, so an id the brain was not offered cannot be applied.

    **Switching mid-research is allowed and is not free.** The engine keeps tech_accumulated
    against the faction, not against the target, so changing target does not zero it here — but
    a brain that re-targets every few turns still finishes nothing, which is the same trap
    base.production has and the reason WorldView.history exists. The response reports the
    accumulated points so a caller can see what is in flight rather than having to assume.
    */
    if (strncmp(line, "apply-tech ", 11) == 0) {
        if (!na_operator_gate("apply-tech")) {
            return;
        }
        int fid = -1;
        int tech_id = -1;
        if (sscanf(line + 11, "%d tech:%d", &fid, &tech_id) != 2
        || fid <= 0 || fid >= MaxPlayerNum) {
            na_cmd_result("apply-tech", "expected: apply-tech <faction_id> tech:<n>", false);
            return;
        }
        // The entity IS the faction, so the argument is used — but only a routed faction on its
        // own turn passes, so naming someone else's faction is refused, not applied.
        if (!na_apply_gate("apply-tech", fid)) {
            return;
        }
        if (tech_id < 0 || tech_id >= MaxTechnologyNum || !tech_avail(tech_id, fid)) {
            na_cmd_result("apply-tech", "technology not available to this faction", false);
            return;
        }
        Faction& plr = Factions[fid];
        const int previous = plr.tech_research_id;
        plr.tech_research_id = tech_id;

        char detail[192];
        snprintf(detail, sizeof(detail), "faction=%d tech=%d now=%s accumulated=%d was=%s",
                 fid, tech_id, Tech[tech_id].name, plr.tech_accumulated,
                 previous >= 0 && previous < MaxTechnologyNum ? Tech[previous].name : "none");
        na_cmd_result("apply-tech", detail, true);

        FILE* lf = na_log_open();
        if (lf) {
            fprintf(lf, "{\"surface_id\":\"faction.tech\",\"engine\":\"thinker\"");
            fprintf(lf, ",\"turn\":%d,\"faction_id\":%d", *CurrentTurn, fid);
            fputs(",\"faction\":\"", lf);
            na_write_escaped(lf, MFactions[fid].noun_faction);
            fprintf(lf, "\",\"chosen\":\"tech:%d\"", tech_id);
            fputs(",\"chosen_name\":\"", lf);
            na_write_escaped(lf, Tech[tech_id].name);
            fprintf(lf, "\",\"tech_accumulated\":%d", plr.tech_accumulated);
            fputs(",\"tier\":\"llm\",\"applied\":\"llm\"}\n", lf);
            fflush(lf);
        }
        return;
    }

    /*
    "apply-se <faction_id> <field> <model>" — change one social-engineering value.

    Legality comes from society_avail, the engine's own test, NOT from the checks the
    observation's action space happens to make. Those two are supposed to agree and this is the
    one that binds: an order can only do what the engine would have allowed.

    The upheaval cost is charged exactly as faction.cpp does it — compute against the proposed
    category, refuse if the faction cannot afford it, then debit and commit through social_set.
    Reimplementing the debit would be how a faction ends up with free social change.

    "se:none" is a legal answer and means keep the current values. It is recorded rather than
    ignored, because a decision to hold is still a decision and coverage counts what fired.
    */
    if (strncmp(line, "apply-se ", 9) == 0) {
        if (!na_operator_gate("apply-se")) {
            return;
        }
        int fid = -1;
        int field = -1;
        int model = -1;
        const bool hold = (sscanf(line + 9, "%d se:none", &fid) == 1);
        if (!hold && (sscanf(line + 9, "%d se:%d:%d", &fid, &field, &model) != 3)) {
            na_cmd_result("apply-se",
                          "expected: apply-se <faction_id> se:<field>:<model> | se:none", false);
            return;
        }
        if (fid <= 0 || fid >= MaxPlayerNum) {
            na_cmd_result("apply-se", "need 0 < faction_id < 8", false);
            return;
        }
        // As apply-tech: the argument is checked against the faction whose turn it is.
        if (!na_apply_gate("apply-se", fid)) {
            return;
        }
        Faction& plr = Factions[fid];

        if (hold) {
            na_cmd_result("apply-se", "no change", true);
            FILE* lf = na_log_open();
            if (lf) {
                fprintf(lf, "{\"surface_id\":\"faction.se\",\"engine\":\"thinker\"");
                fprintf(lf, ",\"turn\":%d,\"faction_id\":%d", *CurrentTurn, fid);
                fputs(",\"chosen\":\"se:none\",\"chosen_name\":\"No change\"", lf);
                fputs(",\"tier\":\"llm\",\"applied\":\"llm\"}\n", lf);
                fflush(lf);
            }
            return;
        }

        if (field < 0 || field >= MaxSocialCatNum || model < 0 || model >= MaxSocialModelNum
        || !society_avail(field, model, fid)) {
            na_cmd_result("apply-se", "social model not available to this faction", false);
            return;
        }

        CSocialCategory soc;
        memcpy(&soc, &plr.SE_Politics, sizeof(soc));
        soc.models[field] = model;
        const int cost = social_upheaval(fid, &soc);
        if (plr.energy_credits <= cost) {
            char detail[128];
            snprintf(detail, sizeof(detail), "upheaval costs %d, reserves %d",
                     cost, plr.energy_credits);
            na_cmd_result("apply-se", detail, false);
            return;
        }

        auto pending = (CSocialCategory*)&plr.SE_Politics_pending;
        pending->models[field] = model;
        plr.energy_credits -= cost;
        plr.SE_upheaval_cost_paid += cost;
        social_set(fid);

        char detail[192];
        snprintf(detail, sizeof(detail), "faction=%d %s -> %s cost=%d reserves=%d",
                 fid, SocialField[field].field_name, SocialField[field].soc_name[model],
                 cost, plr.energy_credits);
        na_cmd_result("apply-se", detail, true);

        FILE* lf = na_log_open();
        if (lf) {
            fprintf(lf, "{\"surface_id\":\"faction.se\",\"engine\":\"thinker\"");
            fprintf(lf, ",\"turn\":%d,\"faction_id\":%d", *CurrentTurn, fid);
            fputs(",\"faction\":\"", lf);
            na_write_escaped(lf, MFactions[fid].noun_faction);
            fprintf(lf, "\",\"chosen\":\"se:%d:%d\"", field, model);
            fputs(",\"chosen_name\":\"", lf);
            na_write_escaped(lf, SocialField[field].soc_name[model]);
            fprintf(lf, "\",\"upheaval_cost\":%d", cost);
            fputs(",\"tier\":\"llm\",\"applied\":\"llm\"}\n", lf);
            fflush(lf);
        }
        return;
    }

    /*
    "apply-hurry <base_id> <hurry|none>" — spend energy credits to finish production early.

    The first apply path that can lose something irreversibly, so it is the strictest. Three
    checks, all the engine's own: can_hurry_item (the engine's rule about what may be rushed),
    a positive hurry_cost, and enough reserves to pay it. An unaffordable order is refused with
    the numbers rather than partially applied.

    hurry_item does the debit and the mineral credit together; doing either by hand would be
    how a faction gets free production.
    */
    if (strncmp(line, "apply-hurry ", 12) == 0) {
        if (!na_operator_gate("apply-hurry")) {
            return;
        }
        int base_id = -1;
        char what[16] = {};
        if (sscanf(line + 12, "%d hurry:%15s", &base_id, what) != 2
        || base_id < 0 || base_id >= *BaseCount || base_id >= MaxBaseNum) {
            na_cmd_result("apply-hurry",
                          "expected: apply-hurry <base_id> hurry:now|hurry:none", false);
            return;
        }
        BASE& base = Bases[base_id];
        // The base's owner pays, so the base's owner is who must be on turn and routed.
        if (!na_apply_gate("apply-hurry", base.faction_id)) {
            return;
        }
        Faction& plr = Factions[base.faction_id];

        if (strcmp(what, "none") == 0) {
            na_cmd_result("apply-hurry", "did not hurry", true);
            FILE* lf = na_log_open();
            if (lf) {
                fprintf(lf, "{\"surface_id\":\"base.hurry\",\"engine\":\"thinker\"");
                fprintf(lf, ",\"turn\":%d,\"base_id\":%d", *CurrentTurn, base_id);
                fputs(",\"chosen\":\"hurry:none\",\"chosen_name\":\"Do not hurry\"", lf);
                fputs(",\"tier\":\"llm\",\"applied\":\"llm\"}\n", lf);
                fflush(lf);
            }
            return;
        }
        if (strcmp(what, "now") != 0) {
            na_cmd_result("apply-hurry", "expected hurry:now or hurry:none", false);
            return;
        }

        const int item = base.item();
        const int total = mineral_cost(base_id, item);
        int remaining = total - base.minerals_accumulated;
        if (remaining < 0) { remaining = 0; }
        const int cost = hurry_cost(base_id, item, remaining);

        if (!base.can_hurry_item() || cost <= 0 || cost > plr.energy_credits) {
            char detail[160];
            snprintf(detail, sizeof(detail), "cannot hurry: cost=%d reserves=%d remaining=%d",
                     cost, plr.energy_credits, remaining);
            na_cmd_result("apply-hurry", detail, false);
            return;
        }

        const int credits_before = plr.energy_credits;
        hurry_item(base_id, remaining, cost);

        char detail[192];
        snprintf(detail, sizeof(detail), "base=%d item=%s cost=%d reserves %d -> %d",
                 base_id, prod_name(item), cost, credits_before, plr.energy_credits);
        na_cmd_result("apply-hurry", detail, true);

        FILE* lf = na_log_open();
        if (lf) {
            fprintf(lf, "{\"surface_id\":\"base.hurry\",\"engine\":\"thinker\"");
            fprintf(lf, ",\"turn\":%d,\"base_id\":%d", *CurrentTurn, base_id);
            fputs(",\"base\":\"", lf);
            na_write_escaped(lf, base.name);
            fputs("\",\"chosen\":\"hurry:now\",\"chosen_name\":\"", lf);
            na_write_escaped(lf, prod_name(item));
            fprintf(lf, "\",\"credits_spent\":%d,\"energy_reserves\":%d",
                    cost, plr.energy_credits);
            fputs(",\"tier\":\"llm\",\"applied\":\"llm\"}\n", lf);
            fflush(lf);
        }
        return;
    }

    /*
    "observe-defend <base_id>" — the base.defend_goal probe.

    Reports the base's CURRENT goal with score 0 and cohort 0, and those two zeros are honest
    rather than lazy: the score exists only inside move_upkeep's sorting pass and cannot be
    recovered afterwards, so inventing one would put a number in the record that no engine ever
    computed. A reader seeing cohort 0 knows this row came from a probe.
    */
    if (strncmp(line, "observe-defend ", 15) == 0) {
        int base_id = -1;
        if (sscanf(line + 15, "%d", &base_id) == 1
        && base_id >= 0 && base_id < *BaseCount) {
            na_observe_base_defend_goal(base_id, Bases[base_id].defend_goal, 0, 0);
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d goal=%d (probe: no score)",
                     base_id, (int)Bases[base_id].defend_goal);
            na_cmd_result("observe-defend", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-defend", detail, false);
        }
        return;
    }

    /*
    "observe-steal <faction_id> <target_faction_id>" — the faction.tech_steal probe.

    Serialiser only, and it reports "nothing taken": calling mod_tech_pick would ask the engine
    to make a real choice, and on the ACQUIRETECH path that choice is consumed by the caller.
    What the probe verifies is the part that has to be right and cannot be checked any other
    way — that the stealable set is the target's techs minus ours, not the research menu.
    */
    if (strncmp(line, "observe-steal ", 14) == 0) {
        int faction_id = -1;
        int target_id = -1;
        if (sscanf(line + 14, "%d %d", &faction_id, &target_id) == 2
        && faction_id > 0 && faction_id < MaxPlayerNum
        && target_id > 0 && target_id < MaxPlayerNum && faction_id != target_id) {
            na_observe_faction_tech_steal(faction_id, target_id, 9999, 1);
            char detail[96];
            snprintf(detail, sizeof(detail), "faction_id=%d target=%d", faction_id, target_id);
            na_cmd_result("observe-steal", detail, true);
        } else {
            na_cmd_result("observe-steal", "need two distinct factions in 1..7", false);
        }
        return;
    }

    /*
    "observe-project <base_id>" — the base.project probe.

    Serialiser only, and it reports a DECLINE for the same reason observe-satellite does:
    find_project reads `random()` in two places, so calling it here could both give an answer
    the game will not repeat and consume a roll the real decision was going to make.

    The weights come from `governor_priorities`, which is exactly how select_build builds the
    Wgov it hands the chooser — so the engine_score column the probe prints is the real one,
    not an approximation of it. That column is the part worth verifying: it is the engine's own
    ranking, and getting it from a different weight source would make the probe agree with
    nothing.
    */
    if (strncmp(line, "observe-project ", 16) == 0) {
        int base_id = -1;
        if (sscanf(line + 16, "%d", &base_id) == 1
        && base_id >= 0 && base_id < *BaseCount) {
            WItem Wgov;
            governor_priorities(Bases[base_id], Wgov);
            na_observe_base_project(base_id, 0, true, Wgov);
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d (reported as a decline)", base_id);
            na_cmd_result("observe-project", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-project", detail, false);
        }
        return;
    }

    /*
    "observe-satellite <base_id>" — the base.satellite probe.

    Serialiser only, and it reports a DECLINE: it does not call find_satellite, because that
    chooser reads a randomised defence bias and a turn-parity skip, so asking it twice in one
    turn can give two answers. A probe that quietly consumed one of those would be reporting a
    decision the game never made. What it does verify — the four options, their availability,
    built counts and goals — is the part that has to be right on the wire.
    */
    if (strncmp(line, "observe-satellite ", 18) == 0) {
        int base_id = -1;
        if (sscanf(line + 18, "%d", &base_id) == 1
        && base_id >= 0 && base_id < *BaseCount) {
            na_observe_base_satellite(base_id, 0, true);
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d (reported as a decline)", base_id);
            na_cmd_result("observe-satellite", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-satellite", detail, false);
        }
        return;
    }

    /*
    "observe-corner <faction_id>" and "observe-council <faction_id>" — the two turn-scope
    probes from na-yd4.

    These two need a probe more than any other surface in the bucket. Cornering the energy
    market requires economic victory enabled, the prerequisite tech, and enough credits; the
    council needs a specific game state. Both fire a handful of times in a whole game, and
    neither can be provoked. Without a probe the serialisers would be unverifiable in practice.

    Serialiser only. `observe-corner` asks corner_market() for the live price and reports what
    the decision WOULD look like, spending nothing; `observe-council` reports eligibility with
    called=false, so it never convenes anything.
    */
    if (strncmp(line, "observe-corner ", 15) == 0) {
        int faction_id = -1;
        if (sscanf(line + 15, "%d", &faction_id) == 1
        && faction_id > 0 && faction_id < MaxPlayerNum) {
            const int cost = corner_market(faction_id);
            na_observe_corner_market(faction_id, cost,
                                     Factions[faction_id].energy_credits, false);
            char detail[96];
            snprintf(detail, sizeof(detail), "faction_id=%d cost=%d", faction_id, cost);
            na_cmd_result("observe-corner", detail, true);
        } else {
            na_cmd_result("observe-corner", "need 0 < faction_id < 8", false);
        }
        return;
    }

    if (strncmp(line, "observe-council ", 16) == 0) {
        int faction_id = -1;
        if (sscanf(line + 16, "%d", &faction_id) == 1
        && faction_id > 0 && faction_id < MaxPlayerNum) {
            const bool eligible = can_call_council(faction_id, 0);
            na_observe_council_call(faction_id, eligible, false);
            char detail[96];
            snprintf(detail, sizeof(detail), "faction_id=%d eligible=%d", faction_id, eligible);
            na_cmd_result("observe-council", detail, true);
        } else {
            na_cmd_result("observe-council", "need 0 < faction_id < 8", false);
        }
        return;
    }

    /*
    "observe-staple <base_id> [stapled]" — the base.staple probe.

    Serialiser only: it reports what the decision would look like right now and stakes nobody.
    `stapled` defaults to 0, so the bare invocation asks "what does the record say if the
    engine declines" — the common case, and the one that never destroys anything.

    Unlike the live path it does NOT gate on consider_staple's eligibility, because a probe that
    went silent exactly when a base was ineligible could not be used to check the wire format,
    which is the job it exists for. The gate is what makes the LIVE record meaningful; it would
    make the probe useless.
    */
    if (strncmp(line, "observe-staple ", 15) == 0) {
        int base_id = -1;
        int stapled = 0;
        const int got = sscanf(line + 15, "%d %d", &base_id, &stapled);
        if (got >= 1 && base_id >= 0 && base_id < *BaseCount) {
            na_observe_base_staple(base_id, stapled != 0);
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d stapled=%d", base_id, stapled != 0);
            na_cmd_result("observe-staple", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-staple", detail, false);
        }
        return;
    }

    /*
    "observe-dialog <label> [file]" — the dialog probe, and the `dialog-stats` report.

    The probe emits one dialog record without a dialog having been raised, which is what makes
    the wire format checkable: most of these fire on rare events (a secret project seized, a
    probe team caught) that cannot be produced on demand.

    `dialog-stats` answers the question the table cannot: how many dialogs the hook actually
    saw, and how many of those it did not recognise. "The table matched nothing" and "no dialog
    was raised" look identical in an empty log and only one of them is a bug — and a high
    unmapped count is not a failure either, it is the inventory this hook exists to collect.
    */
    /*
    `hurry-stats` — which door base.hurry decisions came through (na-4zs).

    The one measurement that settles the bead, and it cannot be taken from the decision log:
    a hurry that bypassed the observer writes no record, so "the surface never fired" and
    "the surface is not routed" are the same empty log.

    Read `raw` FIRST. It is the control: a run where mod_base_hurry was never entered at all
    has measured nothing, and `observed=0 upkeep=0` would otherwise read as "no bypass".
    */
    /*
    `game-state` — who won, how, and is it over (na-clk).

    The win ladder's whole instrument. Without it a harness can report that a run STOPPED and
    nothing about whether the faction we drive won, lost, or simply hit the turn limit — and
    "the process exited" is the one fact a ladder must not confuse with a result.

    Reports the raw `GameState` bits rather than a verdict. The engine sets exactly one victory
    flag and the ladder is the thing that should decide what counts, so a boolean minted here
    would be this file's opinion about a rule that lives in `RULES_VICTORY_*` config.

    Per-faction base counts alongside, because conquest is the victory the flags describe least:
    STATE_VICTORY_CONQUER says a conquest happened, not by whom, and a faction with bases while
    every rival has none is the answer in a form nothing has to interpret.
    */
    /*
    `build-stats` — why is our faction not queueing colony pods? (na-bg4)

    Six numbers, so that "the branch never ran", "it ran and the governor forbade it" and "it ran
    and there was nowhere to go" are different facts rather than one absent base. `reached` is the
    control: if it is 0, nothing else on the line means anything, because the ColonyUnit branch
    was never evaluated for this faction at all.

    `gov` is the base governor bitmask as select_build_inner saw it last. GOV_MAY_PROD_COLONY_POD
    is what the pod branch tests, and a human base carries whatever flags the player left on it —
    which on an unattended run is whatever the engine defaulted to, not a choice anyone made.

    Counters are process-lifetime and reset on load, like move-stats. Read them from a run that
    PLAYED the turns, never from one that resumed into them.
    */
    /*
    `dialog-options <LABEL>` — read one label's action space out of the install (na-4lr).

    Here so the parser is provable without waiting for the game to raise that dialog. The blank
    line that separates prose from buttons is the entire grammar, and a parser that gets it wrong
    fails in the direction that OFFERS THE BRAIN A CHOICE THAT IS NOT THERE — `#ENDOFTURN`'s two
    prose lines look exactly like two buttons. Three labels settle it, and they are worth running
    after any change here:

        dialog-options GOVCITIZENS   -> option_count 2   ("Never mind." / "Assume personal control.")
        dialog-options PSYCHREQUEST  -> option_count 0   prose, blank, then the next label
        dialog-options ENDOFTURN     -> option_count 0   prose that reads like buttons

    Uses the same ScriptFile the engine's own calls pass, so this asks the question the hook asks.
    */
    if (strncmp(line, "dialog-options", 14) == 0) {
        const char* label = line + 14;
        while (*label == ' ') {
            label++;
        }
        NaBuf wb;
        NaBuf* w = &wb;
        na_buf_init(w);
        // `na_dialog_options` is written to APPEND to an object that already has a field, so it
        // leads with a comma. A bare "{" in front of it produces `{,"options":...}` — valid-
        // looking to a human, rejected by any parser. Caught by the runtime check, which is what
        // it is for; the counts were right the whole time and the record was unreadable.
        na_buf_puts(w, "{\"label\":\"");
        na_buf_escaped(w, label);
        na_buf_puts(w, "\"");
        na_dialog_options(w, ScriptFile, label);
        na_buf_puts(w, "}");
        na_cmd_result("dialog-options", (!w->failed && w->data) ? w->data : "{}", true);
        na_buf_free(w);
        return;
    }

    /*
    `withdraw <target> <until_turn>` / `withdraw off` — deliver a withdrawal promise (na-nmg).

    The delivery channel the ruling asks for: the mover runs on the game thread, so the promise
    has to be PUSHED in rather than pulled per unit, and a per-unit round trip is the cost the
    ruling exists to avoid. This is one command and two ints.

        withdraw -1 0     get off ALL foreign territory, no expiry
        withdraw 6 45     get off faction 6's land, expiring after turn 45
        withdraw off      stop enforcing

    `-1` is "all foreign", not "no faction": a directive of `units_in_foreign_territory at_most 0`
    is about everybody's land, and enforcing it against one faction would leave the metric above
    zero while the promise read as kept.

    `withdraw-stats` reports what enforcement actually did. `moved` and `no_base` are separate
    because "nobody was trespassing" and "somebody was and had nowhere to go" both leave the
    metric unchanged and only one of them is the promise being kept.
    */
    /*
    `settle-mode <0|1>` — flip the na-1lj A/B without restarting the game.

    Both arms in ONE game is the point. Two runs on two maps is what this workstream keeps
    mistaking for a comparison: the pod's start, the terrain and the AI neighbours all differ,
    and the effect being chased is a few tiles of movement.
    */
    /*
    `pod-map [radius]` — the terrain around our first colony pod, from the ENGINE'S OWN MAP DATA
    (na-1lj). Written to `na-podmap.txt` rather than returned inline, so no buffer can truncate
    it the way `detail[256]` silently truncated `zoc`.

    Stiwi asked for eyes on the board when the fungus hypothesis is tested, and for the terrain to
    be verified from the save data and not only from pixels. This is the save-data half: a
    screenshot shows what the renderer drew, this shows what the engine believes, and a
    disagreement between them would itself be worth knowing.

    SMAC's grid is diagonal — `mapsq` returns NULL for a coordinate whose parity does not match —
    so half the cells in a rectangular sweep are not tiles at all. They are printed as spaces
    rather than silently skipped, because a reader must be able to tell "no tile here" from "land".
    */
    if (strncmp(line, "pod-map", 7) == 0) {
        int radius = 6;
        const char* arg = line + 7;
        while (*arg == ' ') {
            arg++;
        }
        if (*arg) {
            sscanf(arg, "%d", &radius);
        }
        radius = clamp(radius, 2, 12);
        int px = -1, py = -1, wx = -1, wy = -1;
        for (int i = 0; i < *VehCount; i++) {
            if (Vehs[i].faction_id == *CurrentPlayerFaction && Vehs[i].is_colony()) {
                px = Vehs[i].x;
                py = Vehs[i].y;
                wx = Vehs[i].waypoint_x[0];
                wy = Vehs[i].waypoint_y[0];
                break;
            }
        }
        if (px < 0) {
            na_cmd_result("pod-map", "no colony pod for this faction", false);
            return;
        }
        FILE* fh = fopen("na-podmap.txt", "w");
        if (!fh) {
            na_cmd_result("pod-map", "could not open na-podmap.txt", false);
            return;
        }
        fprintf(fh, "turn %d  faction %d  pod %d,%d  waypoint %d,%d  radius %d\n",
                *CurrentTurn, *CurrentPlayerFaction, px, py, wx, wy, radius);
        fprintf(fh, "P=pod  X=waypoint  F=fungus  ~=ocean  B=base  r=rocky  .=open land"
                    "  (space = no tile at that parity)\n\n");
        for (int y = py - radius; y <= py + radius; y++) {
            for (int x = px - 2 * radius; x <= px + 2 * radius; x++) {
                MAP* sq = mapsq(x, y);
                char c = ' ';
                if (sq) {
                    if (x == px && y == py) {
                        c = 'P';
                    } else if (x == wx && y == wy) {
                        c = 'X';
                    } else if (sq->is_base()) {
                        c = 'B';
                    } else if (is_ocean(sq)) {
                        c = '~';
                    } else if (sq->is_fungus()) {
                        c = 'F';
                    } else if (sq->is_rocky()) {
                        c = 'r';
                    } else {
                        c = '.';
                    }
                }
                fputc(c, fh);
            }
            fputc('\n', fh);
        }
        fclose(fh);
        char detail[160];
        snprintf(detail, sizeof(detail), "na-podmap.txt pod=%d,%d wp=%d,%d radius=%d",
                 px, py, wx, wy, radius);
        na_cmd_result("pod-map", detail, true);
        return;
    }

    if (strncmp(line, "unit-turn", 9) == 0) {
        if (!na_operator_gate("unit-turn")) {
            return;
        }
        const char* arg = line + 9;
        while (*arg == ' ') {
            arg++;
        }
        int mode = 0;
        if (sscanf(arg, "%d", &mode) != 1 || mode < 0 || mode > 1) {
            na_cmd_result("unit-turn", "usage: unit-turn <0|1>", false);
            return;
        }
        na_unit_turn_mode = mode;
        char detail[96];
        snprintf(detail, sizeof(detail), "unit_turn=%d turn=%d", mode, *CurrentTurn);
        na_cmd_result("unit-turn", detail, true);
        return;
    }

    if (strncmp(line, "settle-mode", 11) == 0) {
        if (!na_operator_gate("settle-mode")) {
            return;
        }
        const char* arg = line + 11;
        while (*arg == ' ') {
            arg++;
        }
        int mode = 0;
        if (sscanf(arg, "%d", &mode) != 1 || mode < 0 || mode > 1) {
            na_cmd_result("settle-mode", "usage: settle-mode <0|1>", false);
            return;
        }
        na_settle_mode = mode;
        char detail[96];
        snprintf(detail, sizeof(detail), "settle_mode=%d turn=%d", mode, *CurrentTurn);
        na_cmd_result("settle-mode", detail, true);
        return;
    }

    if (strncmp(line, "withdraw-stats", 14) == 0) {
        char detail[192];
        snprintf(detail, sizeof(detail),
                 "target=%d until=%d turn=%d seen=%d moved=%d no_base=%d",
                 na_withdraw_target, na_withdraw_until, *CurrentTurn,
                 na_withdraw_seen, na_withdraw_moved, na_withdraw_no_base);
        na_cmd_result("withdraw-stats", detail, true);
        return;
    }
    if (strncmp(line, "probe-withdrawal-demand", 23) == 0) {
        if (!na_operator_gate("probe-withdrawal-demand")) {
            return;
        }
        int faction = 0;
        int target = 0;
        if (sscanf(line + 23, "%d %d", &faction, &target) != 2
            || faction <= 0 || faction >= MaxPlayerNum
            || target <= 0 || target >= MaxPlayerNum || faction == target) {
            na_cmd_result("probe-withdrawal-demand",
                          "usage: probe-withdrawal-demand <faction> <target>", false);
            return;
        }
        // demand_withdrawal performs several pieces of diplomacy before it reaches GETOUT and
        // can legitimately stop at an earlier communications dialog. The fixture wants the
        // exact decision seam, not those prerequisites: establish the same globals the engine
        // establishes, then raise the representative Miriam text directly.
        *CurrentPlayerFaction = faction;
        *DiploSecondFaction = target;
        Popup cur_popup = {};
        const int answer = Popup_start(&cur_popup, ScriptFile, "GETOUT3", -1, nullptr,
                                       0x100000, nullptr);
        char detail[128];
        snprintf(detail, sizeof(detail), "faction=%d target=%d answer=%d", faction, target, answer);
        na_cmd_result("probe-withdrawal-demand", detail, true);
        return;
    }
    if (strncmp(line, "probe-foreign-unit", 18) == 0) {
        if (!na_operator_gate("probe-foreign-unit")) {
            return;
        }
        int owner = 0;
        const int faction = *CurrentPlayerFaction;
        int veh_id = -1;
        int tx = -1;
        int ty = -1;
        if (sscanf(line + 18, "%d", &owner) == 1 && owner > 0 && owner < MaxPlayerNum) {
            set_treaty(faction, owner, DIPLO_COMMLINK | DIPLO_UNK_8000000, 1);
            for (int i = 0; i < *VehCount && veh_id < 0; i++) {
                if (Vehs[i].faction_id == faction) {
                    veh_id = i;
                }
            }
            if (veh_id >= 0) {
                const bool ocean = is_ocean(mapsq(Vehs[veh_id].x, Vehs[veh_id].y));
                // Construct a one-step border beside our own base. Using the first naturally
                // owned tile can put an early-game unit on another continent, proving only
                // that an impossible route stays impossible rather than that eviction works.
                for (int i = 0; i < *BaseCount && tx < 0; i++) {
                    if (Bases[i].faction_id != faction) {
                        continue;
                    }
                    for (int j = 0; j < 8; j++) {
                        const int x = wrap(Bases[i].x + NearbyTiles[j][0]);
                        const int y = Bases[i].y + NearbyTiles[j][1];
                        MAP* sq = mapsq(x, y);
                        if (sq && !sq->is_base() && is_ocean(sq) == ocean) {
                            sq->owner = owner;
                            tx = x;
                            ty = y;
                            break;
                        }
                    }
                }
                for (int y = 0; y < *MapAreaY && tx < 0; y++) {
                    for (int x = 0; x < *MapAreaX; x++) {
                        MAP* sq = mapsq(x, y);
                        if (sq && is_ocean(sq) == ocean
                            && whose_territory(faction, x, y, 0, 0) == owner) {
                            tx = x;
                            ty = y;
                            break;
                        }
                    }
                }
            }
        }
        if (veh_id < 0 || tx < 0) {
            na_cmd_result("probe-foreign-unit", "no matching unit or foreign tile", false);
            return;
        }
        Vehs[veh_id].x = tx;
        Vehs[veh_id].y = ty;
        char detail[128];
        snprintf(detail, sizeof(detail), "veh=%d owner=%d x=%d y=%d", veh_id, owner, tx, ty);
        na_cmd_result("probe-foreign-unit", detail, true);
        return;
    }
    if (strncmp(line, "withdraw", 8) == 0) {
        if (!na_operator_gate("withdraw")) {
            return;
        }
        const char* arg = line + 8;
        while (*arg == ' ') {
            arg++;
        }
        int target = 0;
        int until = 0;
        if (strncmp(arg, "off", 3) == 0) {
            target = 0;
            until = 0;
        } else if (sscanf(arg, "%d %d", &target, &until) < 1) {
            na_cmd_result("withdraw", "usage: withdraw <-1|faction_id> [until_turn] | withdraw off",
                          false);
            return;
        }
        if (target >= MaxPlayerNum || target < -1) {
            na_cmd_result("withdraw", "target out of range", false);
            return;
        }
        na_withdraw_until = until;
        na_withdraw_target = target;   // set LAST: the mover must never see a target with a stale expiry
        char detail[128];
        snprintf(detail, sizeof(detail), "target=%d until=%d turn=%d", target, until, *CurrentTurn);
        na_cmd_result("withdraw", detail, true);
        return;
    }

    // Read live faction state, including at load before any decision has run.
    if (strncmp(line, "faction-metrics", 15) == 0) {
        const char* arg = line + 15;
        if (*arg != ' ' && *arg != '\0') {
            na_cmd_result("faction-metrics", "usage: faction-metrics <0..7>", false);
            return;
        }
        while (*arg == ' ') { arg++; }
        // A single digit bounds the parse without integer overflow or partial numbers.
        const int faction_id = (*arg >= '0' && *arg <= '7') ? *arg++ - '0' : -1;
        while (*arg == ' ') { arg++; }
        if (faction_id < 0 || *arg != '\0') {
            na_cmd_result("faction-metrics", "usage: faction-metrics <0..7>", false);
            return;
        }
        if (!is_alive(faction_id)) {
            na_cmd_result("faction-metrics", "faction is dead", false);
            return;
        }
        NaBuf detail;
        na_buf_init(&detail);
        na_buf_printf(&detail, "faction=%d", faction_id);
        na_write_faction_metrics(&detail, faction_id, true);
        na_cmd_result("faction-metrics",
                      detail.failed ? "metrics buffer allocation failed" : detail.data,
                      !detail.failed);
        na_buf_free(&detail);
        return;
    }

    if (strcmp(line, "build-stats") == 0) {
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "player=%d reset_enter=%d reset_managed=%d build_run=%d reached=%d "
                 "no_expand=%d cap=%d no_gov=%d no_site=%d queued=%d gov=0x%X may_pod=%d "
                 "ai_reset_enter=%d ai_build_run=%d",
                 *CurrentPlayerFaction,
                 na_pod_reset_enter, na_pod_reset_managed, na_pod_build_run, na_pod_reached,
                 na_pod_no_expand, na_pod_cap, na_pod_no_gov, na_pod_no_site, na_pod_queued,
                 na_pod_gov_last,
                 na_pod_gov_last >= 0 && (na_pod_gov_last & GOV_MAY_PROD_COLONY_POD) ? 1 : 0,
                 na_pod_reset_enter_ai, na_pod_build_run_ai);
        na_cmd_result("build-stats", detail, true);
        return;
    }

    // Harness-only: reset all game RNG streams on the game thread, even at load.
    if (strcmp(line, "reseed") == 0 || strncmp(line, "reseed ", 7) == 0) {
        const char* digits = line + 6;
        while (*digits == ' ') {
            digits++;
        }
        uint32_t seed = 0;
        bool valid = *digits != '\0';
        for (const char* p = digits; *p && valid; p++) {
            if (*p < '0' || *p > '9') {
                valid = false;
                break;
            }
            uint32_t digit = (uint32_t)(*p - '0');
            if (seed > (UINT32_MAX - digit) / 10) {
                valid = false;
                break;
            }
            seed = seed * 10 + digit;
        }
        if (!valid) {
            na_cmd_result("reseed", "usage: reseed <uint32 decimal 0..4294967295>", false);
            return;
        }
        // Every stream game_init and setup_random seed: the CRT rand (game_srand), the
        // engine game_random (game_reseed), Thinker random() and map_rand.
        game_srand(seed);
        game_reseed(seed);
        random_reseed(seed);
        map_rand.reseed(seed ^ 0xffff);
        char detail[64];
        snprintf(detail, sizeof(detail), "reseed=%u", seed);
        na_cmd_result("reseed", detail, true);
        return;
    }

    if (strcmp(line, "game-state") == 0) {
        char detail[256];
        int n = snprintf(detail, sizeof(detail),
                         "state=0x%X done=%d halted=%d turn=%d player=%d map_seed=%d",
                         *GameState,
                         (*GameState & STATE_GAME_DONE) ? 1 : 0,
                         *GameHalted,
                         *CurrentTurn,
                         *CurrentPlayerFaction,
                         // The map seed, so "did -na-new-game take effect" is a number rather
                         // than an eyeballed map. A seed that is accepted and ignored looks
                         // exactly like one that works, which is the failure na-px5 must not
                         // ship with.
                         *MapRandomSeed);
        const char* kind = "none";
        if (*GameState & STATE_VICTORY_CONQUER) {
            kind = "conquest";
        } else if (*GameState & STATE_VICTORY_DIPLOMATIC) {
            kind = "diplomatic";
        } else if (*GameState & STATE_VICTORY_ECONOMIC) {
            kind = "economic";
        }
        n += snprintf(detail + n, sizeof(detail) - n, " victory=%s bases=", kind);
        for (int f = 1; f < MaxPlayerNum && n < (int)sizeof(detail) - 8; f++) {
            int owned = 0;
            for (int i = 0; i < *BaseCount && i < MaxBaseNum; i++) {
                if (Bases[i].faction_id == f) {
                    owned++;
                }
            }
            n += snprintf(detail + n, sizeof(detail) - n, "%s%d:%d", f > 1 ? "," : "", f, owned);
        }
        na_cmd_result("game-state", detail, true);
        return;
    }

    /*
    `move-stats` — is the human faction's mover running, and where does a colony pod stop?

    Reading the source has now failed twice on this question (na-ywn): first "it must be
    manage_player_units", then "it must be the island". Both were wrong, and both were arrived
    at by reading code that plainly supports the conclusion. A counter at the call site is the
    only thing that has settled a question of this shape here before (na-4zs).

    Four numbers, so that "the mover never ran" and "the mover ran and gave up" are different
    facts rather than one empty log.
    */
    if (strcmp(line, "move-stats") == 0) {
        /*
        The first colony pod's POSITION and its waypoint, live (na-bg4 follow-up).

        `enroute=13` with `retarget=1` is consistent with two opposite stories: a pod walking a
        long way, and a pod not moving at all. A colony pod covers one tile a turn, so thirteen
        turns of travel is perfectly ordinary — which is why the counter alone cannot settle it
        and why reading the source instead would be the fourth wrong answer on this workstream.

        Two readings of `pod=x,y` a few turns apart settle it with no new state and no guesswork.
        `wp=` is where it thinks it is going, so "not moving" and "arrived and did not build" are
        also distinguishable.
        */
        int pod_x = -1;
        int pod_y = -1;
        int pod_wx = -1;
        int pod_wy = -1;
        int pod_order = -1;
        int pod_reg = -1;
        int pod_wpreg = -1;
        int pod_triad = -1;
        int pod_at_base = -1;
        int pod_defend = -1;
        int pod_iter = -1;
        int pod_zoc = -1;
        int pod_state = 0;
        int pod_path = -999;
        int pod_path1 = -999;
        int pod_step_dir = -1;
        int pod_step_x = -1;
        int pod_step_y = -1;
        int pod_step_cost = -1;
        int pod_step_fung = -1;
        int pod_fung = -1;
        int pod_fung_wp = -1;
        int pod_fung_adj = -1;
        int pod_fung_dir = -1;
        const int faction = *CurrentPlayerFaction;
        int pod_spent = -1;
        int pod_speed = -1;
        for (int i = 0; i < *VehCount; i++) {
            if (Vehs[i].faction_id == *CurrentPlayerFaction && Vehs[i].is_colony()) {
                pod_x = Vehs[i].x;
                pod_y = Vehs[i].y;
                pod_wx = Vehs[i].waypoint_x[0];
                pod_wy = Vehs[i].waypoint_y[0];
                /*
                The NULL HYPOTHESIS, and it has to be ruled out before anything cleverer is worth
                chasing (na-1lj): a pod on rough terrain with one move point genuinely IS this
                slow, and one tile in eleven turns would be the game working correctly.

                `spent` against `speed` answers it directly. speed>0 with spent==0 turn after turn
                is a unit that HAS moves and is not using them — the engine is not executing the
                order. spent==speed is a unit spending everything it has, and then the problem is
                terrain or the target, not execution.
                */
                pod_order = Vehs[i].order;
                pod_spent = Vehs[i].moves_spent;
                pod_speed = veh_speed(i, 0);
                /*
                The REGION of the pod's tile and of its destination (na-1lj).

                A land unit cannot walk between two land regions separated by ocean, however
                good the destination looks to a tile-scoring search. If these two numbers differ
                for a TRIAD_LAND pod, the journey is impossible and no amount of movement budget
                will finish it — which is exactly the signature measured: the full allowance
                spent, three times a turn, with zero displacement.

                Cheap to ask and it either closes the question or eliminates the likeliest cause.
                */
                /*
                Is the pod standing IN A BASE, and does the engine consider it needed there?
                (na-1lj)

                The series says a pod that ARRIVES in the field founds its base and a pod that
                is PRODUCED sits still: one pod walked (68,92)->(66,92)->(64,90) and founded a
                base at turn 13, and the next pod sat on that same tile from turn 14 to turn 36
                with a stable waypoint three tiles away. 23 turns, then one tile.

                `defend_tile` is colony_move's own first test and it returns the unit to no
                orders — the one hold in our own code that could do this. `at_base` separates
                "pods do not leave bases" from "this particular pod is stuck".
                */
                MAP* here = mapsq(Vehs[i].x, Vehs[i].y);
                pod_at_base = here && here->is_base() ? 1 : 0;
                pod_defend = here && defend_tile(&Vehs[i], here) ? 1 : 0;
                pod_iter = Vehs[i].iter_count;
                /*
                ZONE OF CONTROL (na-1lj). The last cheap candidate, and the one that fits the
                whole signature: a unit in an enemy ZOC cannot step between tiles adjacent to
                enemy units, so it can be given an order, attempt it, spend its allowance and end
                the turn where it started — intermittently, freeing up when the enemy unit moves.

                `zoc_any` is the same test `mod_enemy_veh` consults when it decides whether a
                unit with a MOVE_TO order can be skipped, so this is the engine's own notion and
                not a second one.
                */
                pod_zoc = zoc_any(Vehs[i].x, Vehs[i].y, faction) ? 1 : 0;
                /*
                The unit's STATE BITS (na-1lj). Two pods on the same tile of the same base, one
                turn apart, behave differently: the one placed at game start walks away and
                settles, the one PRODUCED there holds ORDER_MOVE_TO, spends all three moves every
                turn and never leaves. Whatever differs between them is in here — the automation
                flags `colony_move` used to set (`VSTATE_UNK_40000` / `VSTATE_UNK_2000`) live in
                this word, and 5b60ed2 stopped setting them for player units.

                Printed raw rather than decoded: naming the bits would be this file's guess about
                the engine's meaning, and the point is to SEE which bit differs.
                */
                pod_state = (int)Vehs[i].state;
                /*
                FUNGUS on the pod's tile, its neighbours, and its destination (na-1lj,
                sattler's rules-derived hypothesis).

                Pre-Centauri-Ecology, moving INTO fungus consumes a unit's ENTIRE remaining
                allowance and the entry can fail outright — a per-attempt roll. It is the first
                candidate that predicts the WHOLE signature rather than part of it: full budget
                spent with zero displacement (the failed entry eats it), intermittent (a roll),
                non-positional (it depends on the NEXT tile, which no instrument here had ever
                looked at), and "several still turns then a full-speed sprint" (one roll lands).

                `fung_dir` is the neighbour closest to the waypoint — the tile the pod is most
                likely trying to enter. `fung_adj` counts all eight, so "boxed in by fungus" and
                "one awkward tile" read differently. `fung_wp` covers the site itself being
                fungus.
                */
                /*
                IS THERE A PATH AT ALL? (na-1lj)

                The fixture arms settle it that the freeze is not configuration: the same pod, on
                the same tile, is frozen for seven turns under the default, under settle-mode 1,
                and with the counters showing colony_move being called twice a turn. Same region
                (`reg`==`wpreg`) only says both tiles are land in the same landmass — it does NOT
                say a unit can walk between them. An isthmus held by another faction's units, a
                one-tile neck, or terrain the pathfinder refuses all give "same region" and no
                route.

                `path_cost` returns negative when there is no path. If that is what this reads,
                the pod is obeying an impossible order, `colony_move`'s en-route branch keeps
                saying "carry on" because the DESTINATION is still buildable, and nothing in the
                loop ever asks whether it can be reached.
                */
                /*
                `max_cost` bounds the TOTAL path cost, so passing the unit's speed asks "can I
                arrive THIS TURN" — which is -1 for almost any real journey and would have
                manufactured exactly the answer being looked for. Caught before it was measured.
                Two numbers instead: `path` with a cap far above any real route, where -1 means
                genuinely no route; `path1` with the unit's own speed, which is the question
                colony_move asks.
                */
                pod_path = path_cost(Vehs[i].x, Vehs[i].y, Vehs[i].waypoint_x[0],
                                     Vehs[i].waypoint_y[0], Vehs[i].unit_id, faction, 9999);
                pod_path1 = path_cost(Vehs[i].x, Vehs[i].y, Vehs[i].waypoint_x[0],
                                      Vehs[i].waypoint_y[0], Vehs[i].unit_id, faction,
                                      veh_speed(i, 0));
                /*
                THE FIRST STEP (na-1lj). `path=16` says a route exists and costs 16 movement
                points — about six turns at speed 3 — so the destination is reachable and the pod
                is not obeying an impossible order. It still does not move.

                So ask about the STEP, not the journey: which direction does the engine's own
                pathfinder choose, what tile is that, and what does it cost to enter. A step cost
                above the unit's whole allowance is the one shape that stops a unit dead while
                leaving the route valid — and it is the question every previous instrument here
                asked one level too high.
                */
                pod_step_dir = Path_find(Paths, Vehs[i].x, Vehs[i].y, Vehs[i].waypoint_x[0],
                                         Vehs[i].waypoint_y[0], Vehs[i].unit_id, faction, 0, -1);
                if (pod_step_dir >= 0 && pod_step_dir < 8) {
                    pod_step_x = wrap(Vehs[i].x + BaseOffsetX[pod_step_dir]);
                    pod_step_y = Vehs[i].y + BaseOffsetY[pod_step_dir];
                    pod_step_cost = mod_hex_cost(Vehs[i].unit_id, faction, Vehs[i].x, Vehs[i].y,
                                                 pod_step_x, pod_step_y, 0);
                    MAP* step = mapsq(pod_step_x, pod_step_y);
                    pod_step_fung = step && step->is_fungus() ? 1 : 0;
                }
                MAP* dest = mapsq(Vehs[i].waypoint_x[0], Vehs[i].waypoint_y[0]);
                pod_fung = here && here->is_fungus() ? 1 : 0;
                pod_fung_wp = dest && dest->is_fungus() ? 1 : 0;
                pod_fung_adj = 0;
                pod_fung_dir = -1;
                {
                    int best = 1 << 30;
                    const int wx = Vehs[i].waypoint_x[0];
                    const int wy = Vehs[i].waypoint_y[0];
                    for (const auto& m : iterate_tiles(Vehs[i].x, Vehs[i].y, 1, 9)) {
                        if (!m.sq) {
                            continue;
                        }
                        const int fung = m.sq->is_fungus() ? 1 : 0;
                        pod_fung_adj += fung;
                        if (wx >= 0) {
                            const int d = map_range(m.x, m.y, wx, wy);
                            if (d < best) {
                                best = d;
                                pod_fung_dir = fung;
                            }
                        }
                    }
                }
                MAP* there = mapsq(Vehs[i].waypoint_x[0], Vehs[i].waypoint_y[0]);
                pod_reg = here ? here->region : -1;
                pod_wpreg = there ? there->region : -1;
                pod_triad = Vehs[i].triad();
                break;
            }
        }
        // 256 was too small the moment `zoc` was added and the field came back EMPTY rather than
        // wrong — snprintf truncated at the boundary and the value that vanished was the one
        // being measured. A silent truncation in a diagnostic is worse than a missing field.
        char detail[512];
        snprintf(detail, sizeof(detail),
                 "player=%d enemy_move=%d upkeep_ok=%d colony_move=%d colony_gaveup=%d "
                 "colony_built=%d colony_pass=%d enroute=%d retarget=%d tobase=%d "
                 "pod=%d,%d wp=%d,%d order=%d spent=%d speed=%d reg=%d wpreg=%d triad=%d "
                 "mode=%d left_alone=%d unafford=%d seam_spent=%d at_base=%d defend=%d iter=%d unit_turn=%d zoc=%d "
                 "state=0x%X fung=%d fung_dir=%d fung_adj=%d fung_wp=%d path=%d path1=%d step=%d,%d dir=%d cost=%d sfung=%d",
                 *CurrentPlayerFaction, na_move_enemy, na_move_upkeep_ok,
                 na_move_colony, na_move_colony_gaveup, na_move_colony_built,
                 na_move_colony_pass, na_move_colony_enroute, na_move_colony_retarget,
                 na_move_colony_tobase, pod_x, pod_y, pod_wx, pod_wy,
                 pod_order, pod_spent, pod_speed, pod_reg, pod_wpreg, pod_triad,
                 na_settle_mode, na_move_colony_left_alone, na_move_colony_unaffordable,
                 na_pod_spent_at_seam, pod_at_base, pod_defend, pod_iter,
                 na_unit_turn_mode, pod_zoc, pod_state,
                 pod_fung, pod_fung_dir, pod_fung_adj, pod_fung_wp, pod_path, pod_path1,
                 pod_step_x, pod_step_y, pod_step_dir, pod_step_cost, pod_step_fung);
        na_cmd_result("move-stats", detail, true);
        return;
    }

    if (strcmp(line, "hurry-stats") == 0) {
        char detail[128];
        snprintf(detail, sizeof(detail), "raw=%d observed=%d upkeep=%d double=%d",
                 na_hurry_raw, na_hurry_observed, na_hurry_upkeep, na_hurry_double);
        na_cmd_result("hurry-stats", detail, true);
        return;
    }

    if (strcmp(line, "dialog-stats") == 0) {
        char detail[128];
        snprintf(detail, sizeof(detail),
                 "seen=%d unmapped=%d auto=%d routed=%d route_refused=%d netmsg=%d/%d netmsg_hooked=%d/%d table=%d installed=%d "
                 "reach=%s",
                 na_dialog_seen, na_dialog_unmapped, na_dialog_auto_answered,
                 na_dialog_routed, na_dialog_route_refused,
                 na_dialog_netmsg, na_dialog_netmsg2,
                 na_engine_netmsg_pop ? 1 : 0, na_engine_netmsg_pop_2 ? 1 : 0,
                 NaDialogTableSize, na_engine_popp ? 1 : 0, na_popp_reach);
        na_cmd_result("dialog-stats", detail, true);
        return;
    }

    if (strncmp(line, "observe-dialog ", 15) == 0) {
        char label[64] = {0};
        char file[64] = {0};
        const int got = sscanf(line + 15, "%63s %63s", label, file);
        if (got >= 1) {
            na_observe_dialog(got >= 2 ? file : nullptr, label, 0);
            char detail[160];
            snprintf(detail, sizeof(detail), "label=%s file=%s", label, got >= 2 ? file : "(any)");
            na_cmd_result("observe-dialog", detail, true);
        } else {
            na_cmd_result("observe-dialog", "need a label", false);
        }
        return;
    }

    /*
    "observe-retool <base_id> [chosen_item]" — the base.retool probe.

    Serialiser only: it reports what a switch WOULD cost right now and changes nothing. The
    epic's rule is one surface, one config flag, one probe, and the probe is the load-bearing
    third: a retool decision only fires when a base is mid-build and the chooser wants a
    different category, which is rare enough that the surface is otherwise unverifiable without
    playing until it happens.

    The chosen item defaults to the base's current queue head, which is what select_build would
    return if it kept its mind — so the bare invocation asks "if the chooser ran now, what would
    it record". Pass a second argument to ask about a specific item instead.

    Unlike the live path this does NOT gate on na_retool_penalty: a probe that stayed silent
    exactly when no penalty applies would be unusable for checking the wire format, which is the
    job it exists to do.
    */
    if (strncmp(line, "observe-retool ", 15) == 0) {
        int base_id = -1;
        int chosen = 0;
        const int got = sscanf(line + 15, "%d %d", &base_id, &chosen);
        if (got >= 1 && base_id >= 0 && base_id < *BaseCount) {
            BASE& b = Bases[base_id];
            if (got < 2) {
                chosen = b.item();
            }
            na_observe_base_retool(base_id, b.production_id_last, chosen);
            char detail[128];
            snprintf(detail, sizeof(detail), "base_id=%d prev=%d chosen=%d",
                     base_id, b.production_id_last, chosen);
            na_cmd_result("observe-retool", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-retool", detail, false);
        }
        return;
    }

    /*
    "observe-hurry <base_id>" — the base.hurry probe.

    Serialiser only: reports the current numbers with native_hurried = 0, so it never spends
    credits. Reads live minerals and reserves, which for a probe is exactly right — the point is
    to see what the brain would see right now.
    */
    if (strncmp(line, "observe-hurry ", 14) == 0) {
        int base_id = -1;
        if (sscanf(line + 14, "%d", &base_id) == 1
        && base_id >= 0 && base_id < *BaseCount) {
            BASE& b = Bases[base_id];
            na_observe_base_hurry(base_id, b.item(), b.minerals_accumulated,
                                  Factions[b.faction_id].energy_credits, 0);
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d of %d", base_id, *BaseCount);
            na_cmd_result("observe-hurry", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-hurry", detail, false);
        }
        return;
    }

    /*
    "observe-gov <base_id>" — the base.governor_config probe.

    Serialiser only. governor_priorities() writes to the WItem it is handed and
    touches no game state, so resolving the weights here costs nothing and cannot
    change the base, which is what makes this safe to run mid-game at any time.

    Emits whether or not the deterministic tier is enabled, on purpose: the case
    worth being able to inspect is precisely the one where it is OFF and the base
    is running the flat all-ones weighting, because that is the state the surface
    exists to expose.
    */
    if (strncmp(line, "observe-gov ", 12) == 0) {
        int base_id = -1;
        if (sscanf(line + 12, "%d", &base_id) == 1
        && base_id >= 0 && base_id < *BaseCount) {
            BASE& b = Bases[base_id];
            /*
            An AI-owned base has no governor config to report: gov_config() hands
            it ~0u and governor_priorities takes the faction-character branch, so
            probing one would write no line. Say so rather than return a success
            the log cannot corroborate.
            */
            if (!is_human(b.faction_id)) {
                char detail[96];
                snprintf(detail, sizeof(detail),
                    "base_id=%d is AI-owned (faction %d); surface is player-only",
                    base_id, b.faction_id);
                na_cmd_result("observe-gov", detail, false);
                return;
            }
            WItem Wgov = {};
            na_gov_probing = 1;
            governor_priorities(b, Wgov);
            na_gov_probing = 0;
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d of %d", base_id, *BaseCount);
            na_cmd_result("observe-gov", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-gov", detail, false);
        }
        return;
    }

    /*
    "observe-abandon <base_id>" — the base.abandon probe.

    Serialiser only: it asks na_should_abandon_base what the tier WOULD answer and
    records that, without resetting production and without completing any pod. The
    verdict comes from the real function rather than a copy of the rule.

    Unlike the in-game hook this does not require a colony pod to be queued, and
    that is deliberate — the surface fires so rarely that waiting for the natural
    conditions is exactly the unverifiability the probes exist to fix. It reports
    item_id -1 when nothing is queued, so a reader can tell a hypothetical from a
    live decision.
    */
    if (strncmp(line, "observe-abandon ", 16) == 0) {
        int base_id = -1;
        if (sscanf(line + 16, "%d", &base_id) == 1
        && base_id >= 0 && base_id < *BaseCount) {
            BASE& b = Bases[base_id];
            int item = b.item();
            int pod = (item >= 0 && item < MaxProtoNum
                && Units[item].plan == PLAN_COLONY) ? item : -1;
            na_abandon_probing = 1;
            na_observe_base_abandon(base_id, na_should_abandon_base(base_id) ? 1 : 0, pod);
            na_abandon_probing = 0;
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d pod=%d", base_id, pod);
            na_cmd_result("observe-abandon", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-abandon", detail, false);
        }
        return;
    }

    /*
    "observe-hq-escape <base_id>" — the base.hq_escape probe.

    Answers "if this base fell right now, would the HQ move, and where" without
    capturing or spending. Uses the capture path's own chooser, so the destination
    it names is the one the game would actually pick.

    Does not require base_id to hold the headquarters: the surface is rare enough
    that waiting for a real HQ capture is exactly the unverifiability probes exist
    to fix. A base that is not the HQ still reports a truthful destination for the
    hypothetical.
    */
    if (strncmp(line, "observe-hq-escape ", 18) == 0) {
        int base_id = -1;
        if (sscanf(line + 18, "%d", &base_id) == 1
        && base_id >= 0 && base_id < *BaseCount) {
            na_hq_probing = 1;
            na_probe_base_hq_escape(base_id);
            na_hq_probing = 0;
            char detail[96];
            snprintf(detail, sizeof(detail), "base_id=%d is_hq=%d", base_id,
                has_fac_built(FAC_HEADQUARTERS, base_id) ? 1 : 0);
            na_cmd_result("observe-hq-escape", detail, true);
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "need 0 <= base_id < %d", *BaseCount);
            na_cmd_result("observe-hq-escape", detail, false);
        }
        return;
    }

    na_cmd_result(line, "unknown command", false);
}


/*
=============================================================================
Input channel — a worker thread, so it survives modal dialogs
=============================================================================

The command channel above is polled from the window procedure, which the engine stops
calling while a modal dialog runs its own nested message pump. That is exactly when we
most need to send input: the file picker is modal, and it is the one thing standing
between an unattended run and a loaded game.

So input gets its own thread. Three facts make this safe and sufficient:

  - The startup screen DOES respond to posted messages. Verified: an in-process
    click on LOAD GAME opened the picker. Driving menus was never the problem; the
    poller dying was.
  - PostMessage is thread-safe and merely queues a message. This thread never touches
    engine state, so the engine's own thread-unsafety is not in play.
  - A modal pump still dispatches queued messages, so input posted from here reaches
    the dialog exactly as a real click would.

Deliberately a SEPARATE file from the command channel. Sharing one file would mean two
readers racing to consume it, and the resulting double-dispatch would be intermittent
and horrible to debug. Two files, two owners, no race:

    na-input    -> this thread. Input only: click, key.
    na-command  -> the window procedure. Everything that touches engine state.

Anything that reads or mutates game state (shot, load, enter) must NOT be handled here:
those have to run on the engine's own thread.
*/

static const char* NA_INPUT_PATH = "na-input";
static const char* NA_INPUT_RESULT = "na-input-result";

// Set by the window procedure; read by the thread. Volatile because the thread has no
// other reason to re-read it, and a cached value would be a null handle forever.

/*
This thread must NOT use stdio. Thinker replaces the CRT's file locking with one global
FileLock mutex covering every stdio call (patch.cpp:14-20, 1148-1159), and our DLL shares
msvcrt with the game — so fopen from here takes the same lock the game holds. The file
picker does directory I/O and holds that lock across its modal wait, which deadlocked
this thread on the first fopen after the dialog opened. Measured: the thread served one
command, then stopped forever while the game stayed alive.

Win32 file APIs bypass the CRT and that lock entirely, so everything here uses
CreateFile / ReadFile / WriteFile / DeleteFile.
*/
static bool na_read_file_raw(const char* path, char* buf, DWORD cap) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, cap - 1, &got, NULL);
    CloseHandle(h);
    if (!ok) {
        return false;
    }
    buf[got] = '\0';
    return true;
}

static void na_write_file_raw(const char* path, const char* text) {
    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ,
                           NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD wrote = 0;
    WriteFile(h, text, (DWORD)strlen(text), &wrote, NULL);
    CloseHandle(h);
}

static void na_input_result(const char* cmd, const char* detail, bool ok) {
    char buf[512];
    snprintf(buf, sizeof(buf),
        "{\"channel\":\"input\",\"command\":\"%s\",\"detail\":\"%s\",\"ok\":%s,\"halted\":%d}\n",
        cmd, detail, ok ? "true" : "false", *GameHalted);
    na_write_file_raw(NA_INPUT_RESULT, buf);
}

static DWORD WINAPI na_input_thread(LPVOID) {
    unsigned long ticks = 0;
    for (;;) {
        Sleep(200);
        /*
        Heartbeat, so "the thread is dead or blocked" and "the thread is running but not
        seeing the command file" stop being the same observation. Two wrong diagnoses were
        made guessing at that difference; this settles it in one run.
        */
        ticks++;
        if (ticks % 5 == 0) {
            char hb[160];
            snprintf(hb, sizeof(hb), "{\"ticks\":%lu,\"hwnd\":%d,\"halted\":%d}\n",
                     ticks, na_input_hwnd ? 1 : 0, *GameHalted);
            na_write_file_raw("na-input-heartbeat", hb);
        }
        HWND hwnd = na_input_hwnd;
        if (!hwnd) {
            continue;
        }
        char line[512] = {};
        if (!na_read_file_raw(NA_INPUT_PATH, line, sizeof(line))) {
            continue;
        }
        DeleteFileA(NA_INPUT_PATH);
        // Only the first line matters.
        for (char* c = line; *c; c++) {
            if (*c == '\n' || *c == '\r') { *c = '\0'; break; }
        }

        for (int i = (int)strlen(line) - 1; i >= 0; i--) {
            if (line[i]=='\n'||line[i]=='\r'||line[i]==' '||line[i]=='\t') { line[i]='\0'; }
            else { break; }
        }
        if (!line[0]) {
            continue;
        }

        if (strncmp(line, "click ", 6) == 0) {
            int x = 0, y = 0;
            if (sscanf(line + 6, "%d %d", &x, &y) == 2) {
                LPARAM pos = MAKELPARAM(x, y);
                PostMessageA(hwnd, WM_MOUSEMOVE, 0, pos);
                PostMessageA(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pos);
                PostMessageA(hwnd, WM_LBUTTONUP, 0, pos);
                char d[64]; snprintf(d, sizeof(d), "%d,%d", x, y);
                na_input_result("click", d, true);
            } else {
                na_input_result("click", "expected: click <x> <y>", false);
            }
        } else if (strncmp(line, "dclick ", 7) == 0) {
            // A double click, for list entries that need one to confirm.
            int x = 0, y = 0;
            if (sscanf(line + 7, "%d %d", &x, &y) == 2) {
                LPARAM pos = MAKELPARAM(x, y);
                PostMessageA(hwnd, WM_MOUSEMOVE, 0, pos);
                PostMessageA(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pos);
                PostMessageA(hwnd, WM_LBUTTONUP, 0, pos);
                PostMessageA(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, pos);
                PostMessageA(hwnd, WM_LBUTTONUP, 0, pos);
                char d[64]; snprintf(d, sizeof(d), "%d,%d", x, y);
                na_input_result("dclick", d, true);
            } else {
                na_input_result("dclick", "expected: dclick <x> <y>", false);
            }
        } else if (strncmp(line, "key ", 4) == 0) {
            int vk = 0;
            if (sscanf(line + 4, "%d", &vk) == 1 && vk > 0) {
                PostMessageA(hwnd, WM_KEYDOWN, (WPARAM)vk, 0);
                PostMessageA(hwnd, WM_KEYUP, (WPARAM)vk, 0);
                char d[64]; snprintf(d, sizeof(d), "vk=%d", vk);
                na_input_result("key", d, true);
            } else {
                na_input_result("key", "expected: key <vk-code>", false);
            }
        } else if (strncmp(line, "text ", 5) == 0) {
            // Type a string as WM_CHAR, for filling a filename field.
            const char* t = line + 5;
            for (const char* c = t; *c; c++) {
                PostMessageA(hwnd, WM_CHAR, (WPARAM)(unsigned char)*c, 0);
            }
            na_input_result("text", t, true);
        } else {
            na_input_result(line, "unknown input command", false);
        }
    }
    return 0;
}

// Start once, from the window procedure, so the handle is already valid.
void na_input_start(void* hwnd_raw) {
    static bool started = false;
    na_input_hwnd = (HWND)hwnd_raw;
    if (started) {
        return;
    }
    started = true;
    HANDLE h = CreateThread(NULL, 0, na_input_thread, NULL, 0, NULL);
    if (h) {
        CloseHandle(h);
    }
}

// ---------------------------------------------------------------- config

/*
thinker.ini -> NaConfig, kept here rather than in main.cpp's option_handler.

The 22 settings used to be fifty lines of `else if (MATCH(...))` inside that
function, in a file upstream edits constantly. A table says the same thing in
one line each and puts the whole ini-key-to-field mapping somewhere a reader can
see at once.

The KEYS still carry the na_ prefix the fields dropped. That asymmetry is
deliberate: thinker.ini is a user-facing contract, and renaming its keys would
silently reset every configured option to its default on the next launch — the
worst kind of breakage, because the game would start and play, just not the way
it was configured to.
*/
struct NaOption {
    const char* key;
    int NaConfig::* field;
};

static const NaOption NaOptions[] = {
    {"llm_factions", &NaConfig::llm_factions},
    {"llm_timeout_ms", &NaConfig::llm_timeout_ms},
    {"na_governor_policy", &NaConfig::governor_policy},
    {"na_abandon_policy", &NaConfig::abandon_policy},
    {"na_hq_escape_policy", &NaConfig::hq_escape_policy},
    {"na_odp_attack_policy", &NaConfig::odp_attack_policy},
    {"na_tech_trade_policy", &NaConfig::tech_trade_policy},
    {"na_energy_loan_policy", &NaConfig::energy_loan_policy},
    {"na_base_swap_policy", &NaConfig::base_swap_policy},
    {"na_board_state", &NaConfig::board_state},
    {"na_retool_observe", &NaConfig::retool_observe},
    {"na_dialog_observe", &NaConfig::dialog_observe},
    {"na_dialog_auto", &NaConfig::dialog_auto},
    {"na_dialog_route", &NaConfig::dialog_route},
    {"na_dialog_entry_hook", &NaConfig::dialog_entry_hook},
    {"na_dialog_netmsg_hook", &NaConfig::dialog_netmsg_hook},
    {"na_staple_observe", &NaConfig::staple_observe},
    {"na_endgame_observe", &NaConfig::endgame_observe},
    {"na_satellite_observe", &NaConfig::satellite_observe},
    {"na_project_observe", &NaConfig::project_observe},
    {"na_tech_steal_observe", &NaConfig::tech_steal_observe},
    {"na_defend_goal_observe", &NaConfig::defend_goal_observe},
    {"na_name_observe", &NaConfig::name_observe},
    {"na_yield_observe", &NaConfig::yield_observe},
    {"na_operator_verbs", &NaConfig::operator_verbs},};

bool na_option_handler(Config* cf, const char* name, const char* value) {
    for (const NaOption& opt : NaOptions) {
        if (strcmp(name, opt.key) == 0) {
            cf->na.*opt.field = atoi(value);
            return true;
        }
    }
    // The one option that is not an int, and not in NaConfig: it is a
    // std::string global because Config is memcpy-ed around by engine code.
    if (strcmp(name, "llm_endpoint") == 0) {
        char buf[INI_MAX_LINE];
        strcpy_n(buf, INI_MAX_LINE, value);
        char* p = strtrim(buf);
        if (strlen(p)) {
            llm_endpoint = p;
        }
        debug("llm_endpoint %s\n", llm_endpoint.c_str());
        return true;
    }
    return false;
}
