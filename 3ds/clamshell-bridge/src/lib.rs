// Copyright: Anki 3DS and Clamshell contributors
// License: GNU AGPL, version 3 or later; http://www.gnu.org/licenses/agpl.html

//! Anki's backend for Clamshell's C++ app.
//!
//! One C entry point, `clamshell_call(method, json)`, returns a JSON object:
//! the method's result, or `{"error": "..."}`. The collection, scheduling,
//! card rendering and sync are upstream Anki code; this file only adapts
//! them to the calls the 3DS interface makes.

#![feature(alloc_error_hook)]

// links getrandom() etc., which Rust's std needs on the 3DS
extern crate shim_3ds;
// and the pthreads Rust's std expects on Horizon
extern crate pthread_3ds;

use std::ffi::c_char;
use std::ffi::CStr;
use std::ffi::CString;
use std::path::Path;
use std::sync::Mutex;

use anki::collection::Collection;
use anki::collection::CollectionBuilder;
use anki::prelude::I18n;
use anki::services::CardRenderingService;
use anki::services::CardsService;
use anki::services::DecksService;
use anki::services::NotesService;
use anki::services::SchedulerService;
use anki::services::TagsService;
use anki::sync::collection::normal::SyncActionRequired;
use anki::sync::login::SyncAuth;
use anki::timestamp::TimestampMillis;
use anki::timestamp::TimestampSecs;
use anki_3ds_sync_transport::NativeSyncClient;
use anki_proto::card_rendering::rendered_template_node::Value as NodeValue;
use anki_proto::card_rendering::RenderExistingCardRequest;
use anki_proto::scheduler::queued_cards::QueuedCard;
use futures::executor::block_on;
use serde_json::json;
use serde_json::Value;

type Result<T> = std::result::Result<T, String>;

struct Session {
    col: Option<Collection>,
    path: String,
    ca_file: String,
    current: Option<QueuedCard>,
}

static SESSION: Mutex<Session> = Mutex::new(Session {
    col: None,
    path: String::new(),
    ca_file: String::new(),
    current: None,
});

fn err<E: std::fmt::Display + std::fmt::Debug>(e: E) -> String {
    let shown = e.to_string();
    let detail = format!("{e:?}");
    if detail.len() > shown.len() + 4 && detail.len() < 600 {
        format!("{shown} ({detail})")
    } else {
        shown
    }
}

/// Runs `method` with JSON `args`; the result is a malloc'd JSON string the
/// caller frees with `clamshell_free`.
#[no_mangle]
pub extern "C" fn clamshell_call(method: *const c_char, args: *const c_char) -> *mut c_char {
    let method = unsafe { CStr::from_ptr(method) }.to_string_lossy().into_owned();
    let args = unsafe { CStr::from_ptr(args) }.to_string_lossy().into_owned();
    // Network calls wait in block_on, which needs a thread Rust created itself
    // (the app's main thread was never set up by Rust's runtime); the rest run
    // here directly, which saves a thread switch per call.
    if !matches!(method.as_str(), "login" | "sync" | "full_download" | "post") {
        let out = run_call(&method, &args);
        return CString::new(out).unwrap_or_default().into_raw();
    }
    let (reply_tx, reply_rx) = std::sync::mpsc::channel();
    let sent = worker().lock().unwrap_or_else(|p| p.into_inner()).send((method, args, reply_tx));
    let out = match sent {
        Ok(()) => reply_rx.recv().unwrap_or_else(|_| json!({ "error": "the backend stopped" }).to_string()),
        Err(_) => json!({ "error": "the backend isn't running" }).to_string(),
    };
    CString::new(out).unwrap_or_default().into_raw()
}

type Job = (String, String, std::sync::mpsc::Sender<String>);


fn worker() -> &'static Mutex<std::sync::mpsc::Sender<Job>> {
    static WORKER: std::sync::OnceLock<Mutex<std::sync::mpsc::Sender<Job>>> = std::sync::OnceLock::new();
    WORKER.get_or_init(|| {
        let (tx, rx) = std::sync::mpsc::channel::<Job>();
        let spawned = std::thread::Builder::new()
            .name("anki-backend".into())
            .stack_size(4 * 1024 * 1024)
            .spawn(move || {
                for (method, args, reply) in rx {
                    let _ = reply.send(run_call(&method, &args));
                }
            });
        if spawned.is_err() {
            trace("couldn't start the backend thread");
        }
        Mutex::new(tx)
    })
}

/// The call in progress, for crash.txt.
static CURRENT_CALL: Mutex<String> = Mutex::new(String::new());

const CRASH_FILE: &str = "sdmc:/3ds/clamshell/crash.txt";

fn write_crash(what: &str) {
    use std::io::Write;
    let call = CURRENT_CALL.try_lock().map(|c| c.clone()).unwrap_or_else(|_| "?".into());
    if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(CRASH_FILE) {
        let _ = writeln!(f, "{} backend {what} (during {call})", TimestampSecs::now().0);
    }
}

/// Panics and failed allocations abort the app; note why first.
fn install_crash_hooks() {
    std::panic::set_hook(Box::new(|info| write_crash(&format!("panic: {info}"))));
    std::alloc::set_alloc_error_hook(|layout| {
        let heap = unsafe { anki_3ds_transport_heap_used() };
        // no allocating here: format into a fixed buffer
        let mut buf = [0u8; 96];
        let mut w = &mut buf[..];
        use std::io::Write;
        let _ = write!(w, "out of memory: {} bytes wanted, {} in use", layout.size(), heap);
        let used = 96 - w.len();
        write_crash(std::str::from_utf8(&buf[..used]).unwrap_or("out of memory"));
    });
}

extern "C" {
    fn anki_3ds_transport_heap_used() -> u32;
    fn clamshell_vfs_stats(out: *mut u64);
}

fn run_call(method: &str, args: &str) -> String {
    if let Ok(mut c) = CURRENT_CALL.try_lock() {
        c.clear();
        c.push_str(method);
    }
    let method = method.to_string();
    let args = args.to_string();
    let started = std::time::Instant::now();
    let out = match serde_json::from_str::<Value>(if args.is_empty() { "{}" } else { &args }) {
        Ok(args) => {
            let mut session = SESSION.lock().unwrap_or_else(|p| p.into_inner());
            match dispatch(&mut session, &method, &args) {
                Ok(v) => v,
                Err(e) => json!({ "error": e }),
            }
        }
        Err(e) => json!({ "error": format!("bad arguments: {e}") }),
    };
    trace(&format!(
        "< {method} {} ms{}",
        started.elapsed().as_millis(),
        out.get("error").map(|e| format!(" error: {e}")).unwrap_or_default()
    ));
    out.to_string()
}

static TRACE: Mutex<Option<String>> = Mutex::new(None);

/// Appends a line to the trace file set with `trace_file` (self-test builds).
fn trace(line: &str) {
    if let Some(path) = TRACE.lock().unwrap_or_else(|p| p.into_inner()).as_ref() {
        use std::io::Write;
        if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(path) {
            let _ = writeln!(f, "{line}");
        }
    }
}

#[no_mangle]
pub extern "C" fn clamshell_free(s: *mut c_char) {
    if !s.is_null() {
        unsafe { drop(CString::from_raw(s)) };
    }
}

fn s(args: &Value, key: &str) -> String {
    args.get(key).and_then(Value::as_str).unwrap_or("").to_string()
}
fn i(args: &Value, key: &str) -> i64 {
    args.get(key).and_then(Value::as_i64).unwrap_or(0)
}

fn col(session: &mut Session) -> Result<&mut Collection> {
    session.col.as_mut().ok_or_else(|| "no collection open".to_string())
}

fn dispatch(session: &mut Session, method: &str, args: &Value) -> Result<Value> {
    match method {
        "init" => {
            install_crash_hooks();
            session.ca_file = s(args, "ca_file");
            let t = s(args, "trace_file");
            *TRACE.lock().unwrap_or_else(|p| p.into_inner()) = (!t.is_empty()).then_some(t);
            anki_3ds_sqlite_vfs::register().map_err(|c| format!("SQLite storage: {c}"))?;
            Ok(json!({}))
        }
        "set_clock" => set_clock(i(args, "minutes_west") as i32),
        // SD card operations since the last call: counts and milliseconds
        "io_stats" => {
            let mut v = [0u64; 8];
            unsafe { clamshell_vfs_stats(v.as_mut_ptr()) };
            Ok(json!({
                "reads": v[0], "read_ms": v[1], "writes": v[2], "write_ms": v[3],
                "syncs": v[4], "sync_ms": v[5], "other": v[6], "other_ms": v[7],
            }))
        }
        // copy the write-ahead log into the collection file (at safe moments:
        // leaving a deck, closing the lid), so it never grows long
        "checkpoint" => {
            col(session)?
                .storage
                .db
                .execute_batch("pragma wal_checkpoint(passive)")
                .map_err(err)?;
            Ok(json!({}))
        }
        "open" => {
            session.path = s(args, "path");
            open(session)?;
            Ok(json!({}))
        }
        "close" => {
            session.current = None;
            if let Some(c) = session.col.take() {
                c.close(None).map_err(err)?;
            }
            Ok(json!({}))
        }
        "utc_offset" => Ok(json!({ "minutes_west": col(session)?.get_configured_utc_offset() })),
        "set_utc_offset" => {
            let mins = i(args, "minutes_west") as i32;
            let c = col(session)?;
            if c.get_configured_utc_offset() != Some(mins) {
                c.set_configured_utc_offset(mins).map_err(err)?;
            }
            Ok(json!({}))
        }
        "deck_tree" => deck_tree(col(session)?),
        "deck_info" => deck_info(col(session)?, i(args, "id")),
        "set_deck" => {
            session.current = None;
            let _ = DecksService::set_current_deck(col(session)?, anki_proto::decks::DeckId { did: i(args, "id") })
                .map_err(err)?;
            Ok(json!({}))
        }
        "next" => next(session, i(args, "prepared_id")),
        "render" => render(col(session)?, i(args, "card_id")),
        "answer" => answer(session, i(args, "rating") as i32, i(args, "millis")),
        "can_undo" => Ok(json!({ "can_undo": col(session)?.can_undo().is_some() })),
        "undo" => {
            session.current = None;
            let c = col(session)?;
            let was_answer = matches!(c.can_undo(), Some(anki::ops::Op::AnswerCard));
            c.undo().map_err(err)?;
            Ok(json!({ "was_answer": was_answer }))
        }
        "set_path" => {
            session.path = s(args, "path");
            Ok(json!({}))
        }
        "queue_ids" => {
            let q = SchedulerService::get_queued_cards(
                col(session)?,
                anki_proto::scheduler::GetQueuedCardsRequest {
                    fetch_limit: i(args, "limit").max(1) as u32,
                    intraday_learning_only: false,
                },
            )
            .map_err(err)?;
            let ids: Vec<i64> = q.cards.into_iter().filter_map(|c| c.card.map(|c| c.id)).collect();
            Ok(json!({ "ids": ids }))
        }
        "card_op" => card_op(col(session)?, i(args, "card_id"), &s(args, "op"), i(args, "flag")),
        "rebuild_filtered" => {
            session.current = None;
            let n = col(session)?
                .rebuild_filtered_deck(anki::decks::DeckId(i(args, "id")))
                .map_err(err)?
                .output;
            Ok(json!({ "cards": n }))
        }
        "empty_filtered" => {
            session.current = None;
            col(session)?
                .empty_filtered_deck(anki::decks::DeckId(i(args, "id")))
                .map_err(err)?;
            Ok(json!({}))
        }
        "custom_study" => custom_study(session, args),
        "media_refs" => media_refs(col(session)?, args),
        // when this collection last synced (ms, 0 if never), whether it has
        // changed since, and how many reviews haven't been sent
        "sync_state" => {
            let col = col(session)?;
            let (ls, modified): (i64, i64) = col
                .storage
                .db
                .query_row("select ls, mod from col", [], |r| Ok((r.get(0)?, r.get(1)?)))
                .map_err(err)?;
            let reviews: i64 = col
                .storage
                .db
                .query_row("select count() from revlog where usn = -1", [], |r| r.get(0))
                .map_err(err)?;
            Ok(json!({ "last_sync": ls, "changed": modified > ls, "reviews": reviews }))
        }
        "unsynced_reviews" => {
            let n: i64 = col(session)?
                .storage
                .db
                .query_row("select count() from revlog where usn = -1", [], |r| r.get(0))
                .map_err(err)?;
            Ok(json!({ "count": n }))
        }
        "login" => login(session, args),
        "sync" => sync(session, args),
        "full_download" => full_download(session, args),
        "post" => post(session, args),
        _ => Err(format!("unknown method {method}")),
    }
}

fn open(session: &mut Session) -> Result<()> {
    session.current = None;
    if let Some(c) = session.col.take() {
        let _ = c.close(None);
    }
    let path = session.path.clone();
    // Only Clamshell uses these files, so a lock left by an unclean exit (the
    // battery dying, say) is stale: remove it, or the collection won't open.
    for suffix in [".lock", "-wal.lock", "-journal.lock"] {
        let _ = std::fs::remove_dir(format!("{path}{suffix}"));
    }
    anki_3ds_sync_transport::storage::recover(Path::new(&path)).map_err(err)?;
    let col = CollectionBuilder::new(&path)
        .set_tr(I18n::template_only())
        .build()
        .map_err(err)?;
    // Anki asks SQLite for a 40 MB page cache, sized for desktops; 10 MB
    // keeps the parts of the collection studying uses in memory on the 3DS
    // while leaving room for card rendering (16 MB ran the console out).
    // synchronous = normal: with a write-ahead log, a commit no longer waits
    // for the SD card to flush (the slowest thing a 3DS does); the log is
    // still flushed at each checkpoint, and SQLite stays consistent either way.
    // At worst a dead battery loses the last few answers, not the collection.
    col.storage
        .db
        .execute_batch("pragma cache_size = -10000; pragma synchronous = normal")
        .map_err(err)?;
    session.col = Some(col);
    Ok(())
}

// ---------------------------------------------------------------- clock

extern "C" {
    fn anki_set_clock_correction(seconds: i64);
    fn tzset();
}

/// The 3DS clock is local time with no zone; tell the C library and the
/// backend how far it is from UTC.
fn set_clock(minutes_west: i32) -> Result<Value> {
    let east = -minutes_west;
    let zone = format!(
        "UTC{}{:02}:{:02}",
        if east >= 0 { "-" } else { "+" },
        east.abs() / 60,
        east.abs() % 60
    );
    std::env::set_var("TZ", zone);
    unsafe {
        tzset();
        anki_set_clock_correction(i64::from(east) * 60);
    }
    Ok(json!({}))
}

// ---------------------------------------------------------------- decks

fn deck_tree(col: &mut Collection) -> Result<Value> {
    let root = DecksService::deck_tree(
        col,
        anki_proto::decks::DeckTreeRequest {
            now: TimestampSecs::now().0,
        },
    )
    .map_err(err)?;
    let mut rows = Vec::new();
    fn walk(node: &anki_proto::decks::DeckTreeNode, path: &str, rows: &mut Vec<Value>) {
        for child in &node.children {
            let full = if path.is_empty() {
                child.name.clone()
            } else {
                format!("{path}::{}", child.name)
            };
            rows.push(json!({
                "id": child.deck_id,
                "name": child.name,
                "full_name": full,
                "level": child.level,
                "collapsed": child.collapsed,
                "has_children": !child.children.is_empty(),
                "filtered": child.filtered,
                "new": child.new_count,
                "learn": child.learn_count,
                "review": child.review_count,
            }));
            walk(child, &full, rows);
        }
    }
    walk(&root, "", &mut rows);
    Ok(json!({ "decks": rows }))
}

fn deck_info(col: &mut Collection, id: i64) -> Result<Value> {
    let deck = col.get_deck(anki::decks::DeckId(id)).map_err(err)?.ok_or("deck not found")?;
    let preset = match deck.config_id() {
        Some(dcid) => col
            .get_deck_config(dcid, true)
            .map_err(err)?
            .map(|c| c.name)
            .unwrap_or_default(),
        None => String::new(),
    };
    Ok(json!({ "name": deck.human_name(), "preset": preset, "filtered": matches!(deck.kind, anki::decks::DeckKind::Filtered(_)) }))
}

/// Anki's Custom Study: more new cards or reviews today (the deck itself), or a
/// "Custom Study Session" filtered deck (review ahead, forgotten, preview, cram).
/// Returns the deck to study.
fn custom_study(session: &mut Session, args: &Value) -> Result<Value> {
    use anki_proto::scheduler::custom_study_request::cram::CramKind;
    use anki_proto::scheduler::custom_study_request::Cram;
    use anki_proto::scheduler::custom_study_request::Value as V;
    session.current = None;
    let deck_id = i(args, "deck_id");
    let n = i(args, "value").max(1);
    let kind = s(args, "kind");
    let value = match kind.as_str() {
        "new" => V::NewLimitDelta(n as i32),
        "review" => V::ReviewLimitDelta(n as i32),
        "forgot" => V::ForgotDays(n as u32),
        "ahead" => V::ReviewAheadDays(n as u32),
        "preview" => V::PreviewDays(n as u32),
        "cram" => V::Cram(Cram {
            kind: match s(args, "cram").as_str() {
                "due" => CramKind::Due,
                "new" => CramKind::New,
                "review" => CramKind::Review,
                _ => CramKind::All,
            } as i32,
            card_limit: n as u32,
            tags_to_include: vec![],
            tags_to_exclude: vec![],
        }),
        _ => return Err(format!("unknown custom study {kind}")),
    };
    let col = col(session)?;
    col.custom_study(anki_proto::scheduler::CustomStudyRequest {
        deck_id,
        value: Some(value),
    })
    .map_err(err)?;
    let study = if kind == "new" || kind == "review" {
        deck_id
    } else {
        // the session deck, just built
        col.get_deck_id("Custom Study Session").map_err(err)?.map(|d| d.0).unwrap_or(deck_id)
    };
    Ok(json!({ "deck_id": study }))
}

// ---------------------------------------------------------------- study

fn render_nodes(nodes: Vec<anki_proto::card_rendering::RenderedTemplateNode>) -> String {
    let mut out = String::new();
    for node in nodes {
        match node.value {
            Some(NodeValue::Text(t)) => out.push_str(&t),
            Some(NodeValue::Replacement(r)) => out.push_str(&r.current_text),
            None => {}
        }
    }
    out
}

fn render(col: &mut Collection, card_id: i64) -> Result<Value> {
    let rendered = CardRenderingService::render_existing_card(
        col,
        RenderExistingCardRequest {
            card_id,
            browser: false,
            partial_render: false,
        },
    )
    .map_err(err)?;
    let card = CardsService::get_card(col, anki_proto::cards::CardId { cid: card_id }).map_err(err)?;
    let note = NotesService::get_note(col, anki_proto::notes::NoteId { nid: card.note_id }).map_err(err)?;
    let notetype = col
        .get_notetype(anki::notetype::NotetypeId(note.notetype_id))
        .map_err(err)?
        .map(|nt| nt.name.clone())
        .unwrap_or_default();
    let marked = note.tags.iter().any(|t| t.eq_ignore_ascii_case("marked"));
    Ok(json!({
        "card_id": card_id,
        "note_id": card.note_id,
        "notetype_id": note.notetype_id,
        "notetype": notetype,
        "ord": card.template_idx,
        "deck_id": card.deck_id,
        "flags": card.flags,
        "marked": marked,
        "question": render_nodes(rendered.question_nodes),
        "answer": render_nodes(rendered.answer_nodes),
        "css": rendered.css,
    }))
}

/// The card to show now, rendered, plus the id of the one after it so the
/// app can lay that out while the answer is on screen.
/// `prepared_id`: a card the app has already rendered while the previous
/// answer was on screen; if that's the one, its HTML isn't sent again.
fn next(session: &mut Session, prepared_id: i64) -> Result<Value> {
    let col = col(session)?;
    let queued = SchedulerService::get_queued_cards(
        col,
        anki_proto::scheduler::GetQueuedCardsRequest {
            fetch_limit: 2,
            intraday_learning_only: false,
        },
    )
    .map_err(err)?;
    let counts = json!({
        "new": queued.new_count,
        "learn": queued.learning_count,
        "review": queued.review_count,
    });
    let mut cards = queued.cards.into_iter();
    let Some(current) = cards.next() else {
        session.current = None;
        return Ok(json!({ "counts": counts, "card": null }));
    };
    let next_id = cards.next().and_then(|q| q.card.map(|c| c.id)).unwrap_or(0);
    let card_id = current.card.as_ref().ok_or("queue omitted the card")?.id;
    let kind = match current.queue {
        0 => "new",
        1 => "learn",
        _ => "review",
    };
    let labels = SchedulerService::describe_next_states(
        col,
        current.states.clone().ok_or("queue omitted scheduling states")?,
    )
    .map_err(err)?
    .vals;
    let mut card = if card_id == prepared_id {
        json!({ "card_id": card_id, "prepared": true })
    } else {
        render(col, card_id)?
    };
    card["kind"] = json!(kind);
    card["labels"] = json!(labels);
    session.current = Some(current);
    Ok(json!({ "counts": counts, "card": card, "next_id": next_id }))
}

/// rating: 1 Again, 2 Hard, 3 Good, 4 Easy. Answer time is capped like the
/// desktop reviewer does, at the preset's maximum answer seconds.
fn answer(session: &mut Session, rating: i32, millis: i64) -> Result<Value> {
    let current = session.current.take().ok_or("no card is being studied")?;
    let states = current.states.ok_or("queue omitted scheduling states")?;
    let card = current.card.ok_or("queue omitted the card")?;
    let new_state = match rating {
        1 => states.again,
        2 => states.hard,
        3 => states.good,
        4 => states.easy,
        _ => return Err("invalid rating".into()),
    };
    let col = col(session)?;
    let did = if card.original_deck_id != 0 { card.original_deck_id } else { card.deck_id };
    let cap_secs = col
        .get_deck(anki::decks::DeckId(did))
        .map_err(err)?
        .and_then(|d| d.config_id())
        .and_then(|dcid| col.get_deck_config(dcid, true).ok().flatten())
        .map(|c| c.inner.cap_answer_time_to_secs)
        .unwrap_or(60);
    let taken = millis.clamp(0, i64::from(cap_secs) * 1000) as u32;
    let _ = SchedulerService::answer_card(
        col,
        anki_proto::scheduler::CardAnswer {
            card_id: card.id,
            current_state: states.current,
            new_state,
            rating: rating - 1,
            answered_at_millis: TimestampMillis::now().0,
            milliseconds_taken: taken,
        },
    )
    .map_err(err)?;
    Ok(json!({}))
}

fn card_op(col: &mut Collection, card_id: i64, op: &str, flag: i64) -> Result<Value> {
    use anki_proto::scheduler::bury_or_suspend_cards_request::Mode;
    let card = CardsService::get_card(col, anki_proto::cards::CardId { cid: card_id }).map_err(err)?;
    let bury = |col: &mut Collection, cards: Vec<i64>, notes: Vec<i64>, mode: Mode| {
        SchedulerService::bury_or_suspend_cards(
            col,
            anki_proto::scheduler::BuryOrSuspendCardsRequest {
                card_ids: cards,
                note_ids: notes,
                mode: mode as i32,
            },
        )
        .map(|_| ())
        .map_err(err)
    };
    match op {
        "bury" => bury(col, vec![card_id], vec![], Mode::BuryUser)?,
        "bury_note" => bury(col, vec![], vec![card.note_id], Mode::BuryUser)?,
        "suspend" => bury(col, vec![card_id], vec![], Mode::Suspend)?,
        "suspend_note" => bury(col, vec![], vec![card.note_id], Mode::Suspend)?,
        "flag" => {
            let _ = CardsService::set_flag(
                col,
                anki_proto::cards::SetFlagRequest {
                    card_ids: vec![card_id],
                    flag: flag as u32,
                },
            )
            .map_err(err)?;
        }
        "mark" => {
            let note = NotesService::get_note(col, anki_proto::notes::NoteId { nid: card.note_id }).map_err(err)?;
            let req = anki_proto::tags::NoteIdsAndTagsRequest {
                note_ids: vec![card.note_id],
                tags: "marked".into(),
            };
            if note.tags.iter().any(|t| t.eq_ignore_ascii_case("marked")) {
                let _ = TagsService::remove_note_tags(col, req).map_err(err)?;
            } else {
                let _ = TagsService::add_note_tags(col, req).map_err(err)?;
            }
        }
        _ => return Err(format!("unknown card action {op}")),
    }
    let card = CardsService::get_card(col, anki_proto::cards::CardId { cid: card_id }).map_err(err)?;
    let note = NotesService::get_note(col, anki_proto::notes::NoteId { nid: card.note_id }).map_err(err)?;
    let marked = note.tags.iter().any(|t| t.eq_ignore_ascii_case("marked"));
    Ok(json!({ "flags": card.flags, "marked": marked }))
}

/// File names referenced by the notes of the given cards (or a deck's cards).
fn media_refs(col: &mut Collection, args: &Value) -> Result<Value> {
    let mut ids: Vec<i64> = args
        .get("card_ids")
        .and_then(Value::as_array)
        .map(|a| a.iter().filter_map(Value::as_i64).collect())
        .unwrap_or_default();
    let deck = i(args, "deck_id");
    if deck != 0 {
        let name = col.get_deck(anki::decks::DeckId(deck)).map_err(err)?.ok_or("deck not found")?.human_name();
        let search = format!("\"deck:{}\"", name.replace('"', "\\\""));
        ids = col
            .search_cards(&search, anki::search::SortMode::NoOrder)
            .map_err(err)?
            .into_iter()
            .map(|c| c.0)
            .collect();
    }
    let mut names = std::collections::BTreeSet::new();
    let mut seen = std::collections::HashSet::new();
    for cid in ids {
        let card = CardsService::get_card(col, anki_proto::cards::CardId { cid }).map_err(err)?;
        if !seen.insert(card.note_id) {
            continue;
        }
        let note = NotesService::get_note(col, anki_proto::notes::NoteId { nid: card.note_id }).map_err(err)?;
        for field in &note.fields {
            for r in anki::text::extract_media_refs(field) {
                names.insert(r.fname_decoded.into_owned());
            }
        }
    }
    Ok(json!({ "names": names.into_iter().collect::<Vec<_>>() }))
}

// ---------------------------------------------------------------- sync

fn client(session: &Session, args: &Value) -> Result<NativeSyncClient> {
    let endpoint = ammonia::Url::parse(&s(args, "endpoint")).map_err(err)?;
    let mut c = NativeSyncClient::new(SyncAuth {
        hkey: s(args, "hkey"),
        endpoint: Some(endpoint),
        io_timeout_secs: None,
    });
    if !session.ca_file.is_empty() {
        c.ca_file = session.ca_file.clone();
    }
    Ok(c)
}

fn login(session: &mut Session, args: &Value) -> Result<Value> {
    let c = client(session, args)?;
    let auth = block_on(anki::sync::login::sync_login_with_client(
        &s(args, "username"),
        &s(args, "password"),
        &c,
    ))
    .map_err(err)?;
    Ok(json!({
        "hkey": auth.hkey,
        "endpoint": auth.endpoint.map(|u| u.to_string()),
    }))
}

fn sync(session: &mut Session, args: &Value) -> Result<Value> {
    session.current = None;
    // The 3DS's Wi-Fi drops packets, and a sync that times out part way is
    // rolled back on both sides: try again, twice, before giving up.
    let mut attempt = 0;
    let out = loop {
        attempt += 1;
        let c = client(session, args)?;
        match block_on(col(session)?.normal_sync_with_client(c)) {
            Ok(out) => break out,
            Err(e) if attempt < 3 && matches!(e, anki::error::AnkiError::NetworkError { .. }) => {
                trace(&format!("sync attempt {attempt} failed, trying again: {e}"));
                std::thread::sleep(std::time::Duration::from_secs(2));
            }
            Err(e) => return Err(err(e)),
        }
    };
    let (status, upload_ok, download_ok) = match out.required {
        SyncActionRequired::NoChanges => ("no_changes", false, false),
        SyncActionRequired::NormalSyncRequired => ("synced", false, false),
        SyncActionRequired::FullSyncRequired { upload_ok, download_ok } => {
            ("full_required", upload_ok, download_ok)
        }
    };
    Ok(json!({
        "status": status,
        "upload_ok": upload_ok,
        "download_ok": download_ok,
        "message": out.server_message,
        "new_endpoint": out.new_endpoint,
    }))
}

/// Replaces the collection on this 3DS with the server's. Never uploads.
fn full_download(session: &mut Session, args: &Value) -> Result<Value> {
    let c = client(session, args)?;
    if !s(args, "path").is_empty() {
        session.path = s(args, "path");
    }
    session.current = None;
    if session.col.is_none() {
        // a brand-new collection to download into
        let col = CollectionBuilder::new(&session.path)
            .set_tr(I18n::template_only())
            .build()
            .map_err(err)?;
        session.col = Some(col);
    }
    let col = session.col.take().unwrap();
    let result = block_on(col.full_download_with_client(c)).map_err(err);
    open(session)?;
    result.map(|_| json!({}))
}

/// A raw sync-protocol request, for Clamshell's per-deck image downloads.
fn post(session: &mut Session, args: &Value) -> Result<Value> {
    use data_encoding::BASE64;
    let c = client(session, args)?;
    let body = BASE64.decode(s(args, "body").as_bytes()).map_err(err)?;
    let r = c.post_raw(&s(args, "path"), &s(args, "header"), &body).map_err(err)?;
    Ok(json!({ "status": r.status, "body": BASE64.encode(&r.body) }))
}
