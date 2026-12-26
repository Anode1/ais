/* serve.c -- `ais --serve`: an OPTIONAL built-in web GUI. See serve.h.
 *
 * A GUI WRAPPER, not the program: the index, the store and the algorithms live in
 * ais.c, store.c, merge.c, post.c, compact.c. This file only lets a browser drive
 * that engine, and embeds a small web page as a C string (PAGE, below) so the binary
 * stays self-contained -- that blob is HTML/JS, NOT C, and not a sample of how AIS
 * is written. It is the only GUI file under c/. A single-threaded HTTP/1.0 loop on
 * 127.0.0.1 serves the page plus the /api/ routes that call the engine directly: no
 * Python, no framework, no DB. Localhost only, one request at a time; a sync Host
 * runs beside the loop (a child process, a thread on Windows).
 */
#define _DEFAULT_SOURCE          /* htonl, strtok_r */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>       /* strncasecmp: case-insensitive HTTP header match */
#include <sys/stat.h>      /* stat: /api/store checks the path before opening it */
#ifndef _WIN32
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>      /* struct timeval, for the per-client recv timeout */
#include <unistd.h>
#endif

#include "ais.h"
#include "b64.h"           /* base64 a document blob's content onto the line-based wire */
#include "common.h"
#include "doc.h"
#include "find.h"        /* ais_find: the /api/find content search */
#include "secret.h"      /* GUI encrypt: secret_encrypt for the "aisc:" marker */
#include "stats.h"       /* ais_stats: the GUI shows what clean-up would reclaim */
#include "compact.h"     /* tomb_contains: /api/del answers 404 for a deleted id */
#include "locate.h"       /* store_persist: the chosen store is the default next run */
#include "win.h"          /* Winsock + socket shims on native Windows; empty on POSIX */
#include "import.h"       /* import_links_fp: POST /api/import-links */
#include "sync.h"         /* AIS_SYNC_MAX_BLOB: the upload cap */
#include "serve.h"

/* LAN sync (the GUI's Host/Join, mirroring the mobile Sync feature): available
 * where the sync transport is, which is wherever the vendored crypto module is,
 * the same guard sync.c uses. Elsewhere the routes report that the build lacks it. */
#if defined(__has_include) && __has_include("crypto/monocypher.h")
#  define SERVE_HAVE_SYNC 1
#  ifdef _WIN32
#    include <process.h>             /* _beginthreadex: the Host thread */
#  else
#    include <arpa/inet.h>
#    include <sys/wait.h>
#  endif
#  include "crypto/ais_crypto.h"   /* aisc_token */
#  include "sync.h"                /* sync_serve, sync_pull, sync_parse_url, AIS_SYNC_PORT */
#endif

/* ---- the GUI page (HTML + JavaScript, NOT C) ----------------------------
 * The UI, embedded as a string so the binary is self-contained; the
 * one-string-literal-per-line shape is not the project's C style. To change the UI,
 * edit the PAGE string below -- it is the only copy. Vanilla JS; the API is
 * form-encoded keys + a plain-text body/reply (no JSON, and a text/plain POST is a
 * "simple" request, so no CORS preflight). */
/* The due date helper (GUI.md): the calendar button at the right end of a tag
 * field; the date input beside it stays out of sight until the button asks */
#define CALBTN(id) "<button type=button id=" id " class=cal tabindex=-1 aria-label='Remind me on a day' title='Remind me on a day'>" \
    "<svg viewBox='0 0 24 24' width=18 height=18 fill='currentColor' aria-hidden=true><path d='M19 4h-1V2h-2v2H8V2H6v2H5a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h14a2 2 0 0 0 2-2V6a2 2 0 0 0-2-2zm0 16H5V9h14v11z'/></svg></button>"
/* a password shown as typed is text to a phone's keyboard, which would correct it */
#define PWATTR "autocapitalize=off autocorrect=off spellcheck=false"
#define CALDATE(id) "<input type=date id=" id " class=caldate tabindex=-1 aria-label='Day'>"
static const char PAGE[] =
"<!doctype html><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<meta name=theme-color content=#4f5b92><title>AIS</title>"
"<style>"
/* The palette mirrors the Flutter app (Material 3, indigo seed), so the two
 * front ends read as one product. */
":root{--accent:#4f5b92;--fabbg:#dee0ff;--fabfg:#3b4472;--line:#e3e3ea;--muted:#54545e;--bg:#efeff6;--fg:#14141a;--card:#fff;--field:#fafafc;--barbg:rgba(255,255,255,.62);--danger:#a3281c;--onacc:#fff}"
"@media(prefers-color-scheme:dark){:root{--accent:#bbc3ff;--fabbg:#414a71;--fabfg:#dee0ff;--line:#33333e;--muted:#9b9ba7;--bg:#15151b;--fg:#e7e7ef;--card:#23232c;--field:#2b2b35;--barbg:rgba(28,28,36,.72);--danger:#ff8172;--onacc:#1a2151}}"
"*{box-sizing:border-box}html{color-scheme:light dark}"   /* native date/checkbox/scrollbars follow the theme */
"body{font:16px/1.45 system-ui,sans-serif;color:var(--fg);background:var(--bg);margin:0}"
"#bar{position:sticky;top:0;z-index:5;padding:12px 0;background:var(--barbg);"
"backdrop-filter:blur(14px);-webkit-backdrop-filter:blur(14px);border-bottom:1px solid var(--line)}"
".barin{max-width:720px;margin:0 auto;padding:0 1rem}"   /* same measure as #out: header controls line up with the rows */
".titlerow{position:relative;display:flex;align-items:center;gap:.5rem}"
".brand{font-size:1.55rem;font-weight:700}.muted{color:var(--muted)}"
"#count{margin-left:auto;font-size:.8rem}"
".searchrow{display:flex;align-items:center;margin-top:.6rem;background:var(--card);"
"border:1px solid var(--line);border-radius:28px;padding:0 .8rem}"
"#q{flex:1;font:inherit;border:0;outline:none;background:transparent;padding:.85rem .4rem}"
"#out{max-width:720px;margin:0 auto;padding:.5rem 1rem 7rem}"
".hit{position:relative;padding:.85rem 2.8rem .85rem .2rem;border-bottom:1px solid var(--line);word-break:break-word}"
".hit textarea{display:block;width:100%;box-sizing:border-box;font:inherit;color:inherit;padding:.6rem .7rem;border:1px solid var(--accent);border-radius:10px;background:var(--field);resize:none;overflow:hidden}"
".hit .actions{position:sticky;bottom:72px;padding:.6rem 0}.hit.editing .act{display:none}"
".hit:last-child{border-bottom:0}.hit a{color:var(--accent);text-decoration:underline}"
".empty{color:var(--muted);text-align:center;margin-top:3rem}"
".emptyh{color:var(--fg);font-size:1.25rem;font-weight:600;margin:0 0 .4rem}"
"#store{font-family:monospace;font-size:.85rem;word-break:break-all;margin:0 0 .9rem}"
"svg{fill:currentColor;flex:none}"
".iconbtn{border:0;background:none;color:var(--fg);width:48px;height:48px;margin:-8px -12px -8px 0;border-radius:24px;display:inline-flex;align-items:center;justify-content:center;cursor:pointer;flex:none}"
".iconbtn:hover{background:var(--field)}"
/* one popup menu for the header and every tag row; buttons are 48px targets */
".pop{position:absolute;right:0;top:100%;z-index:8;min-width:200px;background:var(--card);border:1px solid var(--line);border-radius:12px;box-shadow:0 6px 20px rgba(0,0,0,.18);padding:.3rem 0;display:flex;flex-direction:column}"
".pop[hidden]{display:none}"
".pop button{border:0;background:none;font:inherit;color:var(--fg);text-align:left;padding:0 1rem;min-height:48px;cursor:pointer;white-space:nowrap}"
".pop button:hover{background:var(--field)}.pop button.danger{color:var(--danger)}"
".filters{display:flex;flex-wrap:wrap;gap:.5rem;margin-top:.6rem}"
".fchip{display:inline-flex;align-items:center;gap:.3rem;min-height:32px;padding:0 .8rem;border:1px solid var(--line);border-radius:8px;background:var(--card);color:var(--fg);font:inherit;font-size:.85rem;cursor:pointer}"
".fchip[aria-pressed=true],.fchip.on{background:var(--fabbg);color:var(--fabfg);border-color:var(--fabbg)}"
".fchip[aria-pressed=true]::before{content:'\\2713'}"
".fchip[hidden]{display:none}.fchipg{display:inline-flex}.fchipg .fchip.on{border-radius:8px 0 0 8px}"
".fchipg .fx{border-radius:0 8px 8px 0;padding:0 .6rem;border-left-color:var(--line)}"
"#tlrange{display:flex;flex-wrap:wrap;gap:.6rem;align-items:center;margin-top:.5rem;font-size:.85rem;color:var(--muted)}"
"#tlrange[hidden]{display:none}#tlrange label{display:flex;align-items:center;gap:.4rem}"
".link{border:0;background:none;color:var(--accent);cursor:pointer;font:inherit;text-decoration:underline;padding:0}"
".fab{position:fixed;right:18px;bottom:78px;border:0;border-radius:18px;padding:.9rem 1.3rem .9rem 1rem;"
"display:inline-flex;align-items:center;gap:.4rem;cursor:pointer;font:inherit;font-weight:600;color:var(--fabfg);background:var(--fabbg);box-shadow:0 3px 10px rgba(0,0,0,.18)}"
"#out:has(.addcta,.editing)~.fab{display:none}"   /* an empty state offers its own Add; an open editor has its Save there */
"#bnav{position:fixed;left:0;right:0;bottom:0;z-index:6;height:64px;display:flex;background:var(--card);border-top:1px solid var(--line);box-shadow:0 -2px 12px rgba(0,0,0,.05)}"
"#bnav button{flex:1;border:0;background:none;padding:0;font:inherit;font-size:.75rem;color:var(--muted);cursor:pointer;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:4px}"
"#bnav .ic{display:flex;align-items:center;justify-content:center;width:56px;height:32px;border-radius:16px}"
"#bnav button.on{color:var(--fg);font-weight:600}#bnav button.on .ic{background:var(--fabbg);color:var(--fabfg)}"
/* outlined icon at rest, filled when its view is the one showing */
"#bnav .f,#bnav .on .o{display:none}#bnav .on .f{display:inline}"
"#sheet,#syncsheet,#editsheet,#dsheet,#storesheet{position:fixed;inset:0;z-index:10;background:rgba(0,0,0,.35);display:flex;align-items:center;justify-content:center}"
"#sheet[hidden],#syncsheet[hidden],#editsheet[hidden],#dsheet[hidden],#storesheet[hidden]{display:none}"
".card{width:100%;max-width:560px;background:var(--card);border-radius:18px;padding:1.2rem;margin:1rem}"
".card h2{margin:0 0 1rem;font-size:1.15rem}"
".card textarea,.card input{width:100%;font:inherit;padding:.7rem .8rem;border:1px solid var(--line);"
"border-radius:10px;margin-bottom:.8rem;background:var(--field)}"
".pw{position:relative}.pw input{padding-right:3.8rem}"
".pw .eye{position:absolute;right:.6rem;top:.7rem;border:0;background:none;color:var(--accent);font:inherit;font-size:.85rem;cursor:pointer;padding:.1rem .3rem}"
".pw input[hidden]~.eye{display:none}"
/* the password row of a locked note, laid out as the Add sheet's */
".unl{display:flex;flex-wrap:wrap;align-items:center;gap:.6rem}.unl .pw{flex:1 1 14rem;max-width:22rem}.unl p{flex:1 0 100%;margin:0;font-size:.9rem}.unl p[hidden]{display:none}"
".unl input{width:100%;font:inherit;padding:.6rem 3.8rem .6rem .8rem;border:1px solid var(--line);border-radius:10px;background:var(--field);color:var(--fg)}"
".unl .actions{position:static;padding:0}.unl .err{color:var(--danger)}"
".actions{display:flex;justify-content:flex-end;gap:.6rem}"
".actions button{font:inherit;padding:.6rem 1.1rem;border-radius:10px;cursor:pointer}"
".ghost{border:1px solid var(--line);background:var(--card)}"
/* Self-contained: the empty-state CTA stands OUTSIDE any .actions row, and
 * inheriting nothing it rendered as a cramped chip -- the first button a new
 * user saw. Inside .actions the same values apply twice, harmlessly. */
".primary{border:0;background:var(--accent);color:var(--onacc);font:inherit;font-weight:600;padding:.6rem 1.1rem;border-radius:10px;cursor:pointer}"
".primary[disabled]{opacity:.45;cursor:default}"
".getbtn{border:0;background:var(--accent);color:var(--onacc);font:inherit;font-weight:600;"
"padding:.7rem 1.4rem;border-radius:22px;cursor:pointer;white-space:nowrap}"
".minibtn{border:1px solid var(--line);background:var(--card);color:var(--muted);font:inherit;"
"font-size:.78rem;padding:.28rem .8rem;border-radius:8px;cursor:pointer}"
".minibtn.active{background:var(--accent);color:var(--onacc);border-color:var(--accent)}"
".daygroup{font-size:.95rem;color:var(--fg);font-weight:700;margin:1.1rem 0 .2rem}"
".meta{font-size:.8rem;color:var(--muted);margin-top:.2rem}"
"#tlfrom,#tlto{font:inherit;border:1px solid var(--line);background:var(--card);color:var(--fg);border-radius:10px;padding:.3rem .5rem;font-size:.85rem}"
".tagrow{position:relative;display:flex;align-items:center;gap:.5rem;min-height:56px;padding-left:.2rem;border-bottom:1px solid var(--line)}"
".taglink{flex:1 1 auto;align-self:stretch;border:0;background:none;color:var(--accent);font:inherit;cursor:pointer;padding:0;text-align:left;word-break:break-word}"
/* the synonyms take the room the name leaves, so they stand beside it */
".tagsyn{flex:1000 1 0;min-width:25%;font-size:.85rem;color:var(--muted);cursor:pointer;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.tagsyn:empty{display:none}"
".tagcount{font-size:.85rem;color:var(--muted);text-align:right;font-variant-numeric:tabular-nums}"
".tagrow .iconbtn{margin:0 -4px 0 0;color:var(--muted)}"
".act{position:absolute;right:0;top:min(50%,2.4rem);transform:translateY(-50%);display:flex;flex-direction:row-reverse;align-items:center;gap:.4rem}"
".actmenu{display:inline-flex;gap:.4rem;background:var(--bg)}.actmenu[hidden]{display:none}"
".actbtn{border:0;background:none;color:var(--muted);font:inherit;font-size:.8rem;cursor:pointer;padding:0;min-width:44px;min-height:44px;display:inline-flex;align-items:center;justify-content:center}"
".actbtn:hover{color:var(--accent)}"
".actbtn.del:hover{color:var(--danger)}"
".actbtn.danger{color:var(--muted)}.actbtn.danger:hover{color:var(--danger)}"
":focus-visible{outline:2px solid var(--accent);outline-offset:2px}"
".actbtn.danger:focus-visible{outline-color:var(--danger)}"
"#dsheet .prev{list-style:none;margin:.2rem 0 .6rem;padding:0;max-height:38vh;overflow-y:auto}"
"#dsheet .prev li{font-size:.8rem;color:var(--muted);padding:.15rem 0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
"#dsheet .lead{color:var(--danger);font-weight:600;margin:.2rem 0}"
"#dsheet .card{max-height:85vh;overflow-y:auto}"
"#dsheet input{font-size:16px}"
"#dsheet .card:focus,#ssheet .card:focus{outline:none}"
"#dsheet .ghost{font:inherit;padding:.6rem 1rem;border-radius:8px;cursor:pointer;color:var(--fg)}"
".danger-btn{background:var(--danger);color:var(--onacc);border:0;border-radius:8px;font:inherit;font-weight:600;padding:.6rem 1rem;cursor:pointer}"
".danger-btn[disabled]{opacity:.45;cursor:not-allowed}"
/* the results' menu beside the count, and the three sheets it and the Tags row
 * menu open: Delete all these items, Rename tag, Synonyms */
"#grpw{position:relative;display:inline-flex}#grpw[hidden]{display:none}#grpbtn{margin:-8px -12px -8px -8px;color:var(--muted)}"
"#gsheet,#rsheet,#ssheet{position:fixed;inset:0;z-index:10;background:rgba(0,0,0,.35);display:flex;align-items:center;justify-content:center}"
"#gsheet[hidden],#rsheet[hidden],#ssheet[hidden]{display:none}"
"#gsheet .card,#rsheet .card,#ssheet .card{max-height:85vh;overflow-y:auto;overflow-wrap:anywhere}#gsheet p{margin:.2rem 0 .6rem}"
"#gsheet .ghost,#rsheet .ghost,#ssheet .ghost{color:var(--fg)}#rsheet input,#ssheet input{font-size:16px}"
".loadmore{display:block;width:100%;margin:1rem 0;padding:.6rem;border:1px solid var(--line);background:var(--card);color:var(--accent);border-radius:8px;cursor:pointer;font:inherit}"
".loadmore:hover{background:var(--field)}"
".chips{display:flex;flex-wrap:wrap;gap:.4rem;margin:.2rem 0 .7rem}"
".chip{display:inline-flex;align-items:center;gap:.35rem;background:var(--field);border:1px solid var(--line);border-radius:16px;padding:.25rem .7rem;font-size:.9rem}"
".chip button{border:0;background:none;color:var(--muted);cursor:pointer;font:inherit;font-size:1rem;line-height:1;padding:.4rem .7rem;margin:-.4rem -.7rem -.4rem -.35rem}"
".chip button:hover{color:var(--danger)}"
/* tag-autocomplete chips are BUTTONS (the .chip rule alone leaves a button its
 * browser font); an empty suggestion row must not keep the .chips margins */
"button.chip{font:inherit;font-size:.9rem;cursor:pointer;color:var(--fg)}"
".chips:empty{display:none}"
/* The project chip: the one tag the page keeps active, first in the search
 * bar and in the Add sheet's tag field (doc/dev/project-chip/SPEC.md). */
".searchrow{position:relative}#q{min-width:0}"
".pchip{display:inline-flex;align-items:center;gap:.3rem;flex:none;max-width:45%;height:34px;padding:0 .25rem 0 .6rem;border-radius:17px;background:var(--fabbg);color:var(--fabfg);font-size:.9rem;font-weight:600}"
".pchip[hidden]{display:none}.pchip.sel{outline:2px solid var(--accent);outline-offset:1px}"
".pchip .pname{overflow:hidden;text-overflow:ellipsis;white-space:nowrap;border:0;background:none;color:inherit;font:inherit;padding:0;cursor:pointer}"
".pchip .px{border:0;background:none;color:var(--fabfg);font:inherit;font-size:.8rem;width:26px;height:26px;border-radius:13px;cursor:pointer;display:inline-flex;align-items:center;justify-content:center;flex:none}"
".pchip .px:hover{background:rgba(0,0,0,.12)}"
"#pmenu{left:0;right:auto;top:calc(100% + 4px)}.pop .cap{font-size:.8rem;color:var(--muted);padding:.4rem 1rem .5rem;white-space:nowrap}"
".tagfield{position:relative;display:flex;align-items:center;flex-wrap:wrap;gap:.4rem;min-height:48px;padding:.25rem .45rem;border:1px solid var(--line);border-radius:10px;margin-bottom:.8rem;background:var(--field)}"
".tagfield input{flex:1;width:auto;min-width:8rem;border:0;margin:0;padding:.45rem .3rem;background:none;outline:none}"
".tagfield:focus-within{outline:2px solid var(--accent);outline-offset:2px}"
/* the calendar button sits over the right end of a plain field (.calw) or
 * closes the tag field's row; its date input is sized away until .open */
".calw{position:relative}.calw input{padding-right:2.6rem}.calw .cal{position:absolute;right:.5rem;top:.5rem}"
".cal{border:0;background:none;color:var(--muted);cursor:pointer;padding:.3rem;flex:none;display:inline-flex;line-height:0}.cal:hover{color:var(--accent)}"
".tagfield .caldate,.calw .caldate{position:absolute;right:0;bottom:0;width:0;height:0;min-width:0;opacity:0;border:0;padding:0;margin:0;flex:none;pointer-events:none}"
".tagfield .caldate.open,.calw .caldate.open{position:static;width:auto;height:auto;opacity:1;pointer-events:auto;padding:.3rem;border:1px solid var(--line);border-radius:8px}"
".scope{font-size:.85rem;color:var(--muted);text-align:center;margin-top:1.4rem}#synline{margin:.2rem 0 .6rem;overflow-wrap:anywhere}"
".tagrow.proj{background:var(--fabbg);border-radius:10px;padding:0 .4rem;margin:0 -.4rem}.tagrow.proj .taglink{color:var(--fabfg);font-weight:600;display:flex;align-items:center;gap:.4rem}"
"#toast{position:fixed;left:50%;bottom:82px;transform:translateX(-50%);z-index:20;display:flex;align-items:center;gap:1rem;background:#2b2b33;color:#fff;padding:.65rem 1.1rem;border-radius:10px;box-shadow:0 4px 16px rgba(0,0,0,.35)}"
"#toast[hidden]{display:none}#toast button{color:#bbc3ff;border:0;background:none;text-decoration:underline;cursor:pointer;font:inherit}"
"@media(max-width:600px){#sheet,#editsheet,#syncsheet,#storesheet{align-items:flex-end}"
"#sheet .card,#editsheet .card,#syncsheet .card,#storesheet .card{margin:0;max-width:none;border-radius:22px 22px 0 0;padding-bottom:1.4rem}"
"#sheet .actions .primary{flex:1;border-radius:24px;padding:.8rem 1.1rem}}"
".card .switch{display:flex;align-items:center;gap:.7rem;cursor:pointer;margin:.1rem 0 .8rem}"
".card .switch input{appearance:none;-webkit-appearance:none;position:relative;flex:none;width:44px;height:26px;margin:0;padding:0;border:0;border-radius:13px;background:var(--line);cursor:pointer}"
".card .switch input::before{content:'';position:absolute;top:3px;left:3px;width:20px;height:20px;border-radius:50%;background:#fff;box-shadow:0 1px 3px rgba(0,0,0,.3);transition:left .15s}"
".card .switch input:checked{background:var(--accent)}.card .switch input:checked::before{left:21px}"
".hint{font-size:.8rem;color:var(--muted);margin:-.55rem 0 .8rem .2rem}"
"</style>"
"<header id=bar><div class=barin><div class=titlerow><span class=brand>AIS</span><span id=count class=muted></span>"
"<span id=grpw hidden><button id=grpbtn class=iconbtn aria-label='Actions for these results' aria-haspopup=menu aria-expanded=false>"
"<svg viewBox='0 0 24 24' width=24 height=24 aria-hidden=true><path d='M6 10c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2zm12 0c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2zm-6 0c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2z'/></svg></button>"
"<div id=grpmenu class=pop role=menu hidden><button id=grpsyn role=menuitem></button><button id=grpdel role=menuitem class=danger>Delete all these items</button></div></span>"
"<button id=menubtn class=iconbtn aria-label='More' aria-haspopup=menu aria-expanded=false>"
"<svg viewBox='0 0 24 24' width=24 height=24 aria-hidden=true><path d='M12 8c1.1 0 2-.9 2-2s-.9-2-2-2-2 .9-2 2 .9 2 2 2zm0 2c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2zm0 6c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2z'/></svg></button>"
"<div id=menu class=pop role=menu hidden><button id=cleanbtn role=menuitem>Free up space</button>"
"<button id=syncbtn role=menuitem>Sync &amp; backup</button><button id=storebtn role=menuitem>Switch library</button>"
"<span id=cnt class=cap hidden></span><span id=ver class=cap hidden></span></div></div>"
"<div class=searchrow><span id=pchip class=pchip hidden>" "<svg viewBox='0 0 24 24' width=16 height=16 aria-hidden=true><path d='M17.63 5.84C17.27 5.33 16.67 5 16 5L5 5.01C3.9 5.01 3 5.9 3 7v10c0 1.1.9 1.99 2 1.99L16 19c.67 0 1.27-.33 1.63-.84L22 12l-4.37-6.16z'/></svg>"
"<button id=pname class=pname aria-haspopup=menu aria-expanded=false></button><button id=pleave class=px aria-label='Leave project'>&#x2715;</button></span>"
"<input id=q type=search placeholder='type tags to filter' autocomplete=off autocapitalize=off autofocus>"
"<button id=seg-recall class=getbtn>Search</button>"
"<div id=pmenu class=pop role=menu hidden><button id=pswitch role=menuitem>Switch project</button>"
"<button id=pleave2 role=menuitem>Leave project</button><span class=cap>Kept on this device</span></div></div>"
"<div id=qsuggest class=chips></div>"   /* tag-autocomplete chips for #q */
"<div id=filters class=filters><button id=anyk class=fchip aria-pressed=false>Any tag</button>"
"<span class=fchipg><button id=datebtn class=fchip aria-expanded=false>Date</button>"
"<button id=tlclear class='fchip on fx' aria-label='Clear dates' hidden>&#x2715;</button></span></div>"
"<div id=tlrange hidden><label>From <input id=tlfrom type=date></label>"
"<label>To <input id=tlto type=date></label></div></div></header>"
"<main id=out><p class=empty>Loading&hellip;</p></main>"
"<button id=addbtn class=fab><svg viewBox='0 0 24 24' width=24 height=24 aria-hidden=true><path d='M19 13h-6v6h-2v-6H5v-2h6V5h2v6h6v2z'/></svg>Add</button>"
"<div id=toast hidden><span>Deleted</span><button id=toastundo>Undo</button></div>"
/* Material Symbols search, schedule and label; .o outlined, .f filled */
"<nav id=bnav><button data-v=recall><span class=ic><svg viewBox='0 0 24 24' width=24 height=24 aria-hidden=true>"
"<path d='M15.5 14h-.79l-.28-.27A6.47 6.47 0 0 0 16 9.5 6.5 6.5 0 1 0 9.5 16c1.61 0 3.09-.59 4.23-1.57l.27.28v.79l5 4.99L20.49 19l-4.99-5zm-6 0C7.01 14 5 11.99 5 9.5S7.01 5 9.5 5 14 7.01 14 9.5 11.99 14 9.5 14z'/></svg></span>Search</button>"
"<button data-v=timeline class=on><span class=ic><svg viewBox='0 0 24 24' width=24 height=24 aria-hidden=true>"
"<path class=o d='M11.99 2C6.47 2 2 6.48 2 12s4.47 10 9.99 10C17.52 22 22 17.52 22 12S17.52 2 11.99 2zM12 20c-4.42 0-8-3.58-8-8s3.58-8 8-8 8 3.58 8 8-3.58 8-8 8zm.5-13H11v6l5.25 3.15.75-1.23-4.5-2.67z'/>"
"<path class=f d='M12 2C6.5 2 2 6.5 2 12s4.5 10 10 10 10-4.5 10-10S17.5 2 12 2zm4.2 14.2L11 13V7h1.5v5.2l4.5 2.7-.8 1.3z'/></svg></span>Recent</button>"
"<button data-v=tags><span class=ic><svg viewBox='0 0 24 24' width=24 height=24 aria-hidden=true>"
"<path class=o d='M17.63 5.84C17.27 5.33 16.67 5 16 5L5 5.01C3.9 5.01 3 5.9 3 7v10c0 1.1.9 1.99 2 1.99L16 19c.67 0 1.27-.33 1.63-.84L22 12l-4.37-6.16zM16 17H5V7h11l3.55 5L16 17z'/>"
"<path class=f d='M17.63 5.84C17.27 5.33 16.67 5 16 5L5 5.01C3.9 5.01 3 5.9 3 7v10c0 1.1.9 1.99 2 1.99L16 19c.67 0 1.27-.33 1.63-.84L22 12l-4.37-6.16z'/></svg></span>Tags</button></nav>"
"<div id=storesheet hidden role=dialog aria-modal=true aria-labelledby=storetitle><div class=card>"
"<h2 id=storetitle>Switch library</h2><p class=muted style='font-size:.85rem;margin:0 0 .2rem'>Open now:</p><p id=store></p>"
"<label for=storepath class=muted style='font-size:.85rem'>Library folder (full path)</label>"
"<input id=storepath autocomplete=off autocapitalize=off spellcheck=false>"
"<div class=actions><button id=storecancel class=ghost>Cancel</button><button id=storeok class=primary>Open</button></div></div></div>"
"<div id=dsheet hidden role=dialog aria-modal=true aria-labelledby=dstitle>""<div class=card tabindex=-1><h2 id=dstitle>Delete these items?</h2>""<p class=lead>This deletes the items, not the tag.</p>""<p id=dsbody class=muted style='font-size:.9rem'></p>""<ul id=dsprev class=prev></ul>""<p><button id=dskeep class=link>Keep the items, remove only the tag</button></p>""<label for=dsname style='font-size:.85rem;color:var(--muted)'>Type the tag name to confirm</label>""<input id=dsname autocomplete=off autocapitalize=off autocorrect=off spellcheck=false>""<div class=row style='display:flex;gap:.5rem;justify-content:flex-end;margin-top:.6rem'>""<button id=dscancel class=ghost>Cancel</button>""<button id=dsgo class=danger-btn disabled>Delete</button></div></div></div>"
/* Delete all these items: the set a tag search matches, counted before it asks */
"<div id=gsheet hidden role=dialog aria-modal=true aria-labelledby=gstitle><div class=card><h2 id=gstitle></h2>"
"<p id=gsbody></p><p id=gsmore hidden></p><p id=gstext hidden>The items found by their text stay.</p>"
"<div class=actions><button id=gscancel class=ghost>Cancel</button><button id=gsgo class=danger-btn>Delete</button></div></div></div>"
/* Rename tag: one field; a name another tag has merges the two */
"<div id=rsheet hidden role=dialog aria-modal=true aria-labelledby=rstitle><div class=card><h2 id=rstitle></h2>"
"<label for=rsname class=muted style='font-size:.85rem'>New name</label>"
"<input id=rsname autocomplete=off autocapitalize=off autocorrect=off spellcheck=false>"
"<p id=rshelp class=hint hidden></p>"
"<div class=actions><button id=rscancel class=ghost>Cancel</button><button id=rsgo class=primary disabled>Rename</button></div></div></div>"
/* Synonyms: the tags a search reads as one with this tag; each change is saved at once */
"<div id=ssheet hidden role=dialog aria-modal=true aria-labelledby=sstitle><div class=card tabindex=-1><h2 id=sstitle></h2>"
"<p>A search for one finds the items of all. Each item keeps its own tags.</p>"
"<div id=sschips class=chips></div>"
"<label for=ssname class=muted style='font-size:.85rem'>Another tag for the same thing</label>"
"<input id=ssname autocomplete=off autocapitalize=off autocorrect=off spellcheck=false>"
"<p id=sshelp class=hint aria-live=polite hidden></p><div id=sssuggest class=chips></div>"   /* tag-autocomplete chips for #ssname */
"<div class=actions><button id=ssclose class=ghost>Close</button><button id=ssadd class=primary disabled>Add</button></div></div></div>"
"<div id=sheet hidden role=dialog aria-modal=true aria-labelledby=addtitle><div class=card><h2 id=addtitle>New item</h2>"
/* The thing being saved first, its tags under it: the same order as the app's
 * Add sheet, and the order anyone describes the action in. */
"<textarea id=v rows=3 aria-label='Text' placeholder='A link, a note, a number...'></textarea>"
"<div id=vkwrap class=tagfield><span id=vkchip class=pchip hidden>" "<svg viewBox='0 0 24 24' width=16 height=16 aria-hidden=true><path d='M17.63 5.84C17.27 5.33 16.67 5 16 5L5 5.01C3.9 5.01 3 5.9 3 7v10c0 1.1.9 1.99 2 1.99L16 19c.67 0 1.27-.33 1.63-.84L22 12l-4.37-6.16z'/></svg>"
"<span id=vkname class=pname></span><button id=vkout class=px aria-label='Leave this item out of the project'>&#x2715;</button></span>"
"<input id=vk aria-label='Tags' placeholder='Tags' autocapitalize=off>" CALBTN("vkcal") CALDATE("vkdate") "</div>"
"<p class=hint>Separate with spaces</p>"
"<div id=vksuggest class=chips></div>"   /* tag-autocomplete chips for #vk */
"<label class=switch><input id=enc type=checkbox role=switch> Lock with a password</label>"
/* Show/Hide on each password field, one state for both (the app's eye icon):
 * a typo in a password nobody can see is the note gone for good. */
"<div class=pw><input id=pp type=password placeholder='Password' " PWATTR " hidden><button type=button class=eye aria-label='Show passwords'>Show</button></div>"
"<div class=pw><input id=pp2 type=password placeholder='Repeat password' " PWATTR " hidden><button type=button class=eye aria-label='Show passwords'>Show</button></div>"
"<p id=ppcaps class=muted style='font-size:.85rem;margin:.1rem 0 .4rem' hidden>Caps Lock is on</p>"
"<p id=ppnote class=muted style='font-size:.85rem;margin:.1rem 0 .8rem' hidden>Forget this password and the note is gone for good.</p>"
"<div class=actions><button id=cancel class=ghost>Cancel</button><button id=save class=primary>Save</button></div>"
"</div></div>"
/* Edit tags: a chip editor (Flutter parity) */
"<div id=editsheet hidden><div class=card><h2>Edit tags</h2>"
"<div id=edchips class=chips></div>"
"<div class=calw><input id=edtag aria-label='Tags' placeholder='Add a tag (space or comma to add)' autocapitalize=off>" CALBTN("edcal") CALDATE("eddate") "</div>"
"<div id=edsuggest class=chips></div>"   /* tag-autocomplete chips for #edtag */
"<div class=actions><button id=edcancel class=ghost>Cancel</button><button id=edsave class=primary>Save</button></div>"
"</div></div>"
/* Sync sheet: mirrors the mobile Sync (Host / Join). One device Hosts and waits;
 * the other Joins with its address + token. Both converge (bidirectional). */
"<div id=syncsheet hidden><div class=card>"
"<h2 id=synctitle>Sync &amp; backup</h2>"
"<p class=muted style='margin:.2rem 0 1rem;font-size:.9rem'>Both devices end up with the same items. One shows a code, the other scans or types it. Same Wi-Fi.</p>"
"<div id=syncpick class=actions style='justify-content:center'>"
"<button id=syncjoinbtn class=ghost>Scan or type a code</button><button id=synchostbtn class=primary>Show a code</button></div>"
/* Tag sync: the same exchange for the items under ONE tag (sync.h). Its own row,
 * so the two buttons above stay the whole-index sync they have always been. */
"<div id=synctagpick><p class=muted style='margin:1rem 0 .5rem;font-size:.85rem;text-align:center'>Or only the items under one tag, with another device:</p>"
"<div class=actions style='justify-content:center'><button id=synctagbtn class=ghost>Sync one tag</button></div>"
"<p class=muted style='margin:1rem 0 .5rem;font-size:.85rem;text-align:center'>No AIS on the other device yet?</p>"
"<div class=actions style='justify-content:center'><button id=getbtn class=ghost>Get AIS on the other device</button></div></div>"
"<div id=synctag hidden>"
"<input id=stag placeholder='Tag' autocomplete=off autocapitalize=off style='margin-bottom:.4rem'>"
"<p class=muted style='margin:0 0 .6rem;font-size:.85rem'>The same tag on both devices. Use a new one to hand over a few items.</p>"
"<p id=stagmsg style='margin:0 0 .6rem;font-size:.85rem;color:var(--danger)'></p>"
"<div class=actions><button id=stagjoin class=ghost>Type the code</button><button id=staghost class=primary>Show a code</button></div></div>"
/* File transfer: no network -- export the whole index to a file, or merge one in
 * (move it by Drive / USB / email). Mirrors the app's Export / Import. */
"<div id=syncfile><p class=muted style='margin:1rem 0 .5rem;font-size:.85rem'>Or a file, moved by Drive, USB or email:</p>"
"<div class=actions style='justify-content:center'><button id=impbtn class=ghost>Import</button><button id=expbtn class=primary>Export</button></div>"
/* Links from another app: a browser's bookmarks file, or the CSV Pocket, Instapaper
 * and Raindrop export (POST /api/import-links). */
"<p class=muted style='margin:1rem 0 .5rem;font-size:.85rem'>Or links from another app (Pocket, Instapaper, Raindrop, or a browser&#39;s bookmarks file):</p>"
"<div class=actions style='justify-content:center'><button id=linksbtn class=ghost>Import bookmarks</button></div>"
/* Auto-sync a shared folder (Syncthing / a cloud folder). One tap runs a pass; the
 * path is remembered and a pass also runs on load and after each change. */
"<p class=muted style='margin:1rem 0 .4rem;font-size:.85rem'>Or keep a shared folder in sync (Syncthing, a cloud drive):</p>"
"<div style='display:flex;gap:.5rem'><input id=syncfld placeholder='/path/to/shared/folder' autocomplete=off style='flex:1'>"
"<button id=syncfldbtn class=getbtn>Sync</button></div>"
"<p id=syncfldmsg class=muted style='margin:.4rem 0 0;font-size:.8rem'></p>"
"<button id=syncfldany class=getbtn style='display:none;margin-top:.4rem'>Sync with it anyway</button></div>"
"<input id=fileimp type=file accept='.aisb' hidden>"
"<input id=filelinks type=file accept='.csv,.html,.htm,text/csv,text/html' multiple hidden>"
/* Host pane: address + token to read off, a QR to scan, and a live status line. */
"<div id=synchost hidden>"
"<p id=hostintro style='margin:.2rem 0 .6rem;font-size:.9rem'>Scan with the phone's camera, or on the other device choose Scan or type a code and enter:</p>"
"<p id=hosttagline hidden style='margin:.2rem 0 .6rem;font-size:.9rem;font-weight:600'></p>"
"<div id=qr style='display:flex;justify-content:center;margin:.4rem 0 .8rem'></div>"
"<div style='font-family:monospace;font-size:.85rem;word-break:break-all;background:var(--field);border:1px solid var(--line);border-radius:10px;padding:.6rem'>"
"<div id=hostaddr></div><div id=hosttok class=muted></div><div id=hosttag class=muted></div></div>"
"<p id=hoststatus class=muted style='margin:.6rem 0 0;font-size:.9rem'>Waiting for the other device...</p></div>"
/* Get AIS: the download page as a code. Apart from the Host pane, whose ais://
 * link only an installed AIS opens and whose wait ends after five minutes. */
"<div id=getais hidden>"
"<p style='margin:.2rem 0 .6rem;font-size:.9rem'>Point its camera at this code and install AIS from the page that opens. Then come back and choose Show a code.</p>"
"<div id=getqr style='display:flex;justify-content:center;margin:.4rem 0 .8rem'></div>"
"<p style='margin:0;font-size:.85rem;text-align:center'><a id=getlink target=_blank rel=noopener></a></p></div>"
/* Join pane: address + token inputs and a status line. */
"<div id=syncjoin hidden>"
"<p id=jointagline hidden style='margin:.2rem 0 .6rem;font-size:.9rem;font-weight:600'></p>"
"<input id=jaddr placeholder='Address' value='http://' style='margin-bottom:.6rem'>"
"<input id=jtok placeholder='Code' style='margin-bottom:.6rem'>"
"<p id=joinhelp class=muted style='margin:0 0 .6rem;font-size:.85rem'>On the other device, choose Show a code. Type its address and code here.</p>"
"<div class=actions><button id=jgo class=primary>Sync</button></div>"
"<p id=joinstatus class=muted style='margin:.6rem 0 0;font-size:.9rem'></p></div>"
"<div class=actions style='margin-top:1rem'><button id=synccancel class=ghost>Close</button></div>"
"</div></div>"
"<script>"
"var $=function(i){return document.getElementById(i)};"
/* `gen` counts view switches. Every loader below appends to #out AFTER an await, so
 * a response landing once the user has moved on would repaint the old view's rows
 * over the new. Each loader captures gen before its fetch and drops a stale result. */
"var view='recall',viewGen=0;"
/* empty-state call-to-action, reused by every empty view */
"var addCTA='<button class=\"primary addcta\" style=\"margin-top:1rem\" onclick=openSheet()>Add</button>';"
/* the first-run screen: what AIS is for, and the one thing to do */
"function pickLinks(){$('filelinks').click()}"
/* the first-run screen also offers the import: a bookmarks file fills the index
 * in one step, where Add fills it one record at a time */
"var emptyCTA='<div class=empty><p class=emptyh>Nothing saved yet</p><p>Save a link, note or password under your own tags.</p>'+addCTA"
"+'<div class=actions style=\"justify-content:center;margin-top:.6rem\"><button id=emptylinks class=ghost style=\"color:var(--fg)\" onclick=pickLinks()>Import bookmarks</button></div></div>';"
/* The CSS rule above hides the fab through :has(), which WebKit before 15.4 does
 * not have; there both Adds would show. Same rule, said in JS, for those. */
"new MutationObserver(function(){$('addbtn').style.display=$('out').querySelector('.addcta,.editing')?'none':''})"
".observe($('out'),{childList:true,subtree:true});"
/* accept a comma as an optional tag separator; collapse extra whitespace, so
 * \"home, wifi\" and \"home   wifi\" both mean the tags home + wifi (Flutter parity) */
"function normkeys(s){return s.replace(/,/g,' ').trim().replace(/\\s+/g,' ')}"
/* due:YYYY-MM-DD for the chosen day: in place of a due:DATE token, else appended */
"function withDueTag(s,day){var re=/^due:\\d{4}(?:-\\d{2}(?:-\\d{2})?)?$/,o=[],i=-1;"
"normkeys(s).split(' ').forEach(function(k){if(!k)return;if(re.test(k)){if(i<0)i=o.length;return}o.push(k)});"
"o.splice(i<0?o.length:i,0,'due:'+day);return o.join(' ')}"
"function ulen(s){return new TextEncoder().encode(s).length}"   /* UTF-8 bytes: the engine's unit */
"var tlBefore=0,tlDay=null,tlN=0,tlPage=100;"   /* timeline paging state */
"var rcAfter=0,rcN=0,rcMore=false,rcQ='',rcOr='';"   /* recall keyset paging */
"var tgAll=[],tgN=0,tgMore=false;"           /* the tag cloud, paged here */
"var dateOpen=false,MON=['Jan','Feb','Mar','Apr','May','Jun','Jul','Aug','Sep','Oct','Nov','Dec'];"
"function anyTag(){return $('anyk').getAttribute('aria-pressed')=='true'}"
/* The project: one tag the page keeps active. Recent lists only its items, a
 * search is ANDed with it, the Add sheet starts with it; the engine sees an
 * ordinary tag. Kept per device and per library, in localStorage under the
 * library path (doc/dev/project-chip/SPEC.md). */
"var proj='',lib='',vkOut=false,rcProj='',rcAll=false,noop=function(){};"
"function esc(s){return s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;')}"
"function projKey(){return 'ais.project:'+lib}"
"function projStore(k){try{if(k)localStorage.setItem(projKey(),k);else localStorage.removeItem(projKey())}catch(e){}}"
"function projLoad(){try{proj=foldKey(localStorage.getItem(projKey())||'')}catch(e){proj=''}projRender()}"
"function projRender(){$('pchip').hidden=!proj;$('pname').textContent=proj;$('vkname').textContent=proj;"
"$('q').placeholder=proj?'more tags':'type tags to filter';$('vkchip').hidden=!proj||vkOut;"
"$('pchip').classList.remove('sel');$('vkchip').classList.remove('sel')}"
"function projApply(k){proj=k;projStore(k);projRender();setView(view)}"
/* the first project ever chosen on this device gets the one-time explanation */
"function projSet(k){var first=false;try{first=!localStorage.getItem('ais.project.said');localStorage.setItem('ais.project.said','1')}catch(e){}"
"projApply(k);if(first)note('Working in '+k+' on this device. New items get this tag.')}"
/* leaving is undoable for 5 s, through the delete's toast and timer */
"function projLeave(){var old=proj;if(!old)return;delFlush();projApply('');toastClaim();$('toast').firstChild.textContent='Left '+old;"
"delCommit=noop;delUndoFn=function(){projApply(old)};$('toast').hidden=false;delTimer=setTimeout(delFlush,5000)}"
/* the engine has no empty tag: a project whose items are all gone ends */
"function projEnded(){var old=proj;proj='';projStore('');projRender();note('Nothing left in '+old+'. The project ended.');setView(view)}"
/* inside a project a row's tag line does not repeat the project */
"function metaKeys(ks){if(!proj)return ks;return ks.split(' ').filter(function(t){return foldKey(t)!=proj}).join(' ')}"
/* a 4 s notice with no Undo, skipped while a delete's Undo owns the toast */
"function note(t){if(delTimer)return;$('toast').firstChild.textContent=t;$('toastundo').hidden=true;$('toast').hidden=false;setTimeout(function(){if(!delTimer)hideToast()},4000)}"
/* once a range is set the Date chip names it: 12-20 Aug, From 3 Sep */
"function dayLbl(d,mon,yr){var p=d.split('-');return(+p[2])+(mon?' '+MON[+p[1]-1]:'')+(yr?' '+p[0]:'')}"
"function rangeLbl(f,t){if(f&&t){if(f==t)return dayLbl(f,1,0);var sy=f.slice(0,4)==t.slice(0,4),sm=sy&&f.slice(5,7)==t.slice(5,7);"
"return dayLbl(f,!sm,!sy)+'\\u2013'+dayLbl(t,1,!sy)}return f?'From '+dayLbl(f,1,0):'Until '+dayLbl(t,1,0)}"
/* The chips act on one view each: Any tag on Search, Date on Recent (the range
 * filters nothing else); Tags has none, so its row is hidden. */
"function dateChip(){var f=$('tlfrom').value,t=$('tlto').value,b=$('datebtn'),on=!!(f||t);"
"b.textContent=on?rangeLbl(f,t):'Date';b.className='fchip'+(on||dateOpen?' on':'');"
"b.setAttribute('aria-expanded',dateOpen?'true':'false');$('tlclear').hidden=!on;"
"$('anyk').hidden=view!='recall';b.parentNode.hidden=view!='timeline';$('filters').hidden=view=='tags'}"
/* menus: one open at a time; near the bottom of the window a menu opens upward */
"function closePops(){[].forEach.call(document.querySelectorAll('.pop'),function(p){p.hidden=true});$('menubtn').setAttribute('aria-expanded','false')}"
"function popToggle(btn,box){var was=box.hidden;closePops();if(!was)return;"
"box.hidden=false;var r=btn.getBoundingClientRect(),h=box.offsetHeight,up=r.bottom+h>window.innerHeight&&r.top>h;"
"box.style.top=up?'auto':'';box.style.bottom=up?'100%':'';btn.setAttribute('aria-expanded','true')}"
"var loadingMore=false;"                        /* one page fetch at a time (infinite scroll) */
/* fillVal: append V to NODE, turning every embedded http(s) URL into a link, not
 * only values that are wholly a URL ("Title - https://..." keeps the title as text). */
"function fillVal(node,v){var re=/https?:\\/\\/[^\\s]+/g,last=0,m;"
"while((m=re.exec(v))!==null){"
"if(m.index>last)node.appendChild(document.createTextNode(v.slice(last,m.index)));"
"var a=document.createElement('a');a.href=m[0];a.textContent=m[0];"
"a.target='_blank';a.rel='noopener';node.appendChild(a);last=m.index+m[0].length}"
"if(last<v.length)node.appendChild(document.createTextNode(v.slice(last)))}"
/* An "aisc:" value shows as an opaque lock + a Reveal button; revealing prompts for
 * the passphrase and decrypts via /api/reveal (passphrase in the POST body, never
 * the URL). The cleartext is shown until the note locks (opLock). */
/* A row's value lives in one span of its own, which also carries it as .val:
 * Unlock and the editor replace that span's content, and the row's tag line and
 * menu stay (issue #4). */
"function showVal(w,v){w.innerHTML='';w.style.whiteSpace='';w.val=v;w.open=null;"
"if(v.indexOf('aisc:')==0)lockView(w,v);else if(v.indexOf('aisdoc:')==0)fillDoc(w,v);else fillVal(w,v)}"
"function valSpan(row,v){var w=document.createElement('span');w.className='val';row.appendChild(w);showVal(w,v);if(notHere(v))row.appendChild(awayBadge());return w}"
"function lockView(w,v){w.innerHTML='';var am=w.parentNode.querySelector('.actmenu');if(am)am.hidden=true;"   /* it may offer copy and edit text */
"var s=document.createElement('span');s.textContent='\\uD83D\\uDD12 locked'+(edOpen&&edOpen.hid&&edOpen.w===w?', unsaved changes kept ':' ');s.style.color='var(--muted)';w.appendChild(s);"
"if(v.indexOf('aisc:@')==0){s.textContent='\\uD83D\\uDD12 locked document. Open it with ais in a terminal.';return}"
"var b=document.createElement('button');b.className='actbtn';b.textContent='Unlock';"
"b.onclick=function(){if(edOpen&&edOpen.w!==w&&(edOpen.pp||edOpen.hid)&&!edLeave())return;revealSecret(w,v)};w.appendChild(b)}"
/* inline password field, not prompt(): prompt() is silently disabled in an
 * installed PWA / app window. */
"async function revealSecret(node,v){node.innerHTML='';"
"function el(t,c,x){var e=document.createElement(t);e.className=c;if(x)e.textContent=x;return e}"
"var f=el('div','unl'),p=el('div','pw'),i=el('input',''),a=el('div','actions'),x=el('button','ghost','Cancel'),u=el('button','primary','Unlock');"
"i.type='password';i.placeholder='Password';i.autocomplete=i.autocapitalize='off';i.setAttribute('autocorrect','off');i.spellcheck=false;"
"var sh=el('button','eye','Show');sh.setAttribute('aria-label','Show password');"
"sh.onclick=function(){var on=i.type=='password';i.type=on?'text':'password';sh.textContent=on?'Hide':'Show';sh.setAttribute('aria-label',on?'Hide password':'Show password');i.focus()};"
"var er=el('p','err');er.setAttribute('role','alert');er.hidden=true;var cl=el('p','muted',$('ppcaps').textContent);cl.hidden=true;capsWatch(i,cl);"
"i.no=function(){var on=node.contains(document.activeElement);lockView(node,v);if(on)node.querySelector('button').focus();rfDo()};"
/* a refused try keeps the field, so the retry is one more try, not a restart */
"function bad(t){er.textContent=t;er.hidden=false;i.focus();i.select()}"
"async function go(){if(u.disabled)return;var pp=i.value,t=null;er.hidden=true;if(!pp){bad('Type the password first.');return}"
"u.disabled=true;try{var r=await fetch('/api/reveal',{method:'POST',body:pp+'\\n'+v});if(r.ok)t=await r.text()}catch(e){}u.disabled=false;"
"if(!i.isConnected)return;"   /* cancelled, or the list moved on, while it opened */
"if(!t){bad(t===null?offMsg:'Wrong password. Try again.');return}"
"while(edOpen&&edOpen.sav)await new Promise(function(r){setTimeout(r,50)});"   /* that save ends first */
"if(!i.isConnected||edOpen&&edOpen.w!==node&&(edOpen.pp||edOpen.hid)&&!edLeave())return;"
"openView(node,t,pp);if(!edOpen||edOpen.w!==node)node.querySelector('button').focus()}"
"i.onkeydown=function(e){if(e.key==='Enter')go();else if(e.key==='Escape')i.no()};u.onclick=go;x.onclick=i.no;"
"p.appendChild(i);p.appendChild(sh);a.appendChild(x);a.appendChild(u);[p,a,er,cl].forEach(function(n){f.appendChild(n)});node.appendChild(f);opStart();i.focus()}"
"var offMsg='Couldn\\'t reach AIS. Check it is still running, then try again.';"
/* a hidden password typed under Caps Lock looks like any other */
"function capsWatch(i,n){var f=function(e){if(e.getModifierState)n.hidden=!e.getModifierState('CapsLock')};i.addEventListener('keydown',f);i.addEventListener('keyup',f)}"
/* the unlocked note: copy and edit text, then its text. The span's .open keeps
 * the text and PP, for the row menu and for the edit to lock the text again,
 * until opLock. An edit that a time limit hid comes back instead. */
"function openView(w,t,pp){if(opW!==w)opLock();opW=w;w.open={t:t,pp:pp};opStart();"
"var h=edOpen;if(h&&h.hid&&h.w===w){h.hid=false;h.pp=pp;h.t=t;h.orig=t.replace(/\\r\\n?/g,'\\n');edMount(h);return}"
"w.innerHTML='';w.style.whiteSpace='pre-wrap';var d=document.createElement('div');w.appendChild(d);fillVal(w,t);"
"var c=document.createElement('button');c.className='actbtn';c.textContent='copy';c.onclick=function(){copyText(t,c)};"
"var e=document.createElement('button');e.className='actbtn';e.textContent='edit text';e.style.marginLeft='.5rem';e.onclick=function(){editVal(w)};"
"d.appendChild(c);if(w.parentNode.dataset.id)d.appendChild(e)}"
/* The one unlocked note (opW) and when it locks (GUI.md): opLock drops its text
 * and password, and the same limits close a password field. Unsaved changes stay in the detached textarea (edOpen.hid)
 * until Unlock or a Discard. */
"var opW=null,opT=0,opHid=0,opTm=0,opAway=120000,opIdle=300000;"
"function opLock(){var w=opW,e=edOpen;if(!w)return;"
"if(e&&e.w===w&&e.ta.isConnected){if(e.sav)return;"
"if(edDirty()){e.hid=true;e.pp=e.t=e.orig=null}else{edOpen=null;w.parentNode.classList.remove('editing')}}"
"opW=null;showVal(w,w.val)}"
"function opStart(){opT=Date.now();clearInterval(opTm);opTm=setInterval(opTick,5000)}"
/* an open password field: a password can stand in it, shown */
"function opField(){return $('out').querySelector('.val input')}"
"function opEnd(){var i=opField();if(i)i.no();opLock();rfDo()}"
/* A sync's reload of the list waits (rfW) while a note is unlocked or edited or
 * a password is being typed; whatever ends that calls rfDo. */
"var rfW=false;"
"function refresh(){rfW=true;rfDo()}"
"function rfDo(){if(rfW&&!opW&&!edOpen&&!opField())setView(view)}"
"function opTick(){var n=Date.now();if(!opW&&!opField())clearInterval(opTm);else if(opHid?n-opHid>=opAway:n-opT>=opIdle)opEnd()}"
/* its row left the screen: deleted, or its group redrawn */
"function opGone(){if(opW&&!opW.getClientRects().length)opLock()}"
"['pointerdown','pointermove','keydown','input','wheel','scroll'].forEach(function(k){document.addEventListener(k,function(){opTick();opT=Date.now()},{capture:true,passive:true})});"
"document.addEventListener('visibilitychange',function(){if(document.hidden)opHid=Date.now();else{opTick();opHid=0;opT=Date.now()}});"
"window.addEventListener('pagehide',opEnd);"
/* Editing a note where it is read (GUI.md). An unlocked note starts from .open;
 * a document starts from its full text, since the row holds a preview. CR and
 * CRLF are folded to LF, as the textarea folds them, so an untouched note
 * compares equal. */
"var edOpen=null;"
"function edDirty(){return !!edOpen&&(!!edOpen.hid||edOpen.ta.isConnected&&edOpen.ta.value!==edOpen.orig)}"
/* a save in progress ends first: its refusal needs the editor */
"function edLeave(){if(edOpen&&edOpen.sav)return false;if(edDirty()&&!confirm('Discard your changes?'))return false;if(edOpen&&(edOpen.hid||edOpen.ta.isConnected))edClose(edOpen);edOpen=null;return true}"
"function edClose(e){edOpen=null;e.w.parentNode.classList.remove('editing');if(e.pp)openView(e.w,e.t,e.pp);else showVal(e.w,e.w.val)}"
"function edSame(id){return !edOpen||edOpen.w.parentNode.dataset.id!=id||edLeave()}"   /* the note's other row may hold the editor */
"async function editVal(w){if(w.val.indexOf('aisc:')==0&&!w.open)return;if(!edLeave())return;if(opW!==w)opLock();var v=w.val,old=v,t=w.open&&w.open.t,pp=w.open&&w.open.pp;"
"if(!pp){t=v;if(v.indexOf('aisdoc:')==0){old=docPath(v);var r=null;try{r=await fetch('/api/doc?v='+encodeURIComponent(old))}catch(x){}"
"if(!r||!r.ok){alert('This note can\\'t be edited here.');return}t=await r.text();if(!w.isConnected||!edLeave())return;if(opW!==w)opLock()}}"
"var ta=document.createElement('textarea');ta.rows=1;ta.setAttribute('aria-label','Text');ta.value=t;"
"if(pp){ta.spellcheck=false;ta.autocomplete='off';ta.setAttribute('autocorrect','off')}"   /* some send the text out */
"var b=document.createElement('div'),no=document.createElement('button'),ok=document.createElement('button');b.className='actions';"
"no.className='ghost';no.textContent='Cancel';ok.className='primary';ok.textContent='Save';b.appendChild(no);b.appendChild(ok);"
"var e=edOpen={w:w,ta:ta,orig:ta.value,old:old,t:t,pp:pp,b:b,busy:function(y){e.sav=ok.disabled=no.disabled=ta.readOnly=y;ok.textContent=y?'Saving\\u2026':'Save'}};"
"no.onclick=function(){if(edLeave())rfDo()};ok.onclick=function(){edPut(e)};"
"ta.onkeydown=function(k){if(k.key==='Escape'&&ta.isConnected&&!edDirty())no.onclick()};"
"ta.oninput=function(){var y=window.scrollY;ta.style.height='auto';ta.style.height=ta.scrollHeight+2+'px';window.scrollTo(0,y)};"
"edMount(e);ta.setSelectionRange(0,0)}"
"function edMount(e){var w=e.w;w.innerHTML='';w.style.whiteSpace='';w.appendChild(e.ta);w.appendChild(e.b);w.parentNode.classList.add('editing');e.ta.oninput();e.ta.focus({preventScroll:true})}"
/* A refusal shows the server's sentence and keeps the editor. On success every
 * row that shows this value (Due lists it twice) is repainted in place. */
"async function edPut(e){function no(){edClose(e);rfDo()}var nv=e.ta.value,id=e.w.parentNode.dataset.id,was=e.w.val;"
"if(!nv.trim()){alert('Type something first.');return}"
"if(nv.indexOf('\\0')>=0){alert(nulMsg);return}"
"if(nv===e.orig){no();return}"
"if(e.pp&&ulen(nv)>6000){alert(lockMsg);return}"
"e.busy(true);var r,t;"
"try{r=await fetch('/api/setvalue?id='+id+(e.pp?'&enc=1':''),{method:'POST',body:(e.pp?e.pp+'\\n':'')+e.old+'\\n'+nv});t=await r.text()}catch(x){r=null}"
"e.busy(false);"
"if(!r||!r.ok){alert(r?t.trim():offMsg);return}"
"var now=t.split('\\n')[1];e.orig=nv;e.t=nv;"
"[].forEach.call(document.querySelectorAll('.hit[data-id=\"'+id+'\"] .val'),function(w){if(w!==e.w&&w.val===was)showVal(w,now)});"
"e.w.val=now;if(edOpen===e)no()}"
"var nulMsg='The text has a hidden character AIS can\\'t store. Retype it and save again.',"
"lockMsg='A locked note holds about 6000 letters, fewer in other alphabets. Split it, or save it without a password.';"
"window.addEventListener('beforeunload',function(e){if(edDirty()){e.preventDefault();e.returnValue=''}});"
/* A document blob comes over the wire as "aisdoc:<base64 of the content>", so the
 * (possibly multi-line) content survives the line-based record split. Decode as
 * UTF-8 bytes and show it verbatim (newlines preserved). */
/* the base64 carries "path\ncontent" (show_value): the first line names the
 * stored blob to /api/doc and /api/setvalue, the rest is the bounded preview */
"function docDecode(v){try{var s=atob(v.slice(7)),b=new Uint8Array(s.length),i;for(i=0;i<s.length;i++)b[i]=s.charCodeAt(i);return new TextDecoder().decode(b)}catch(e){return null}}"
"function docText(v){var d=docDecode(v);return d==null?v:d.slice(d.indexOf('\\n')+1)}"
"function docPath(v){var d=docDecode(v);return d==null?'':d.slice(0,d.indexOf('\\n'))}"
"function fillDoc(node,v){var d=document.createElement('div');d.style.whiteSpace='pre-wrap';d.textContent=docText(v);node.appendChild(d)}"
/* 'not on this device' (Flutter parity): a present doc blob arrives as
 * aisdoc:<content>; an absent one falls through as the raw 'blobs/' path, as does a
 * file:// or absolute path, neither reachable from a browser. Badge those. */
"function notHere(v){return v.indexOf('blobs/')==0||v.indexOf('file://')==0||v.charAt(0)=='/'}"
"function awayBadge(){var s=document.createElement('span');s.textContent=' \\u2601';"
"s.title='Not on this device: open it on the desktop, or mount that disk.';"
"s.style.color='var(--muted)';s.style.marginLeft='.3rem';return s}"
/* Recall is keyset-paged: `more` appends the next page (id >
 * rcAfter) instead of reloading. Recall emits ascending, so rcAfter tracks the
 * largest id shown. */
"async function recall(more){if(!more){if(!edLeave())return;opLock()}"
/* a new search settles a pending Delete all these items */
"if(!more&&gdPend){gdStale=true;delFlush()}"
"var o=$('out');var qq=normkeys($('q').value);var g=viewGen;"
"if(!more){if(!qq)return;rcAfter=0;rcN=0;rcQ=qq;rcOr=anyTag()?'&or=1':'';rcProj=rcAll?'':proj;rcAll=false;o.className='';o.innerHTML=''}"
"if(!rcQ)return;"
/* inside a project the AND query carries the project; an OR query keeps the
 * typed tags ORed and drops the rows not filed under it (meta names the tags) */
"var u='/api/get?syn=1&keys='+encodeURIComponent(rcProj&&!rcOr?rcProj+' '+rcQ:rcQ)+rcOr+'&meta=1&count='+tlPage+(rcAfter>0?'&after='+rcAfter:'');"
"var L=(await(await fetch(u)).text()).split('\\n').filter(function(s){return s.length});"
"try{await synLoad()}catch(e){}"
"if(g!=viewGen)return;"                                  /* the view moved on: drop it */
"var mb=$('rcmore');if(mb)mb.remove();var full=L.length==tlPage;"
"if(L.length)rcAfter=+L[L.length-1].slice(0,L[L.length-1].indexOf('|'));"   /* the cursor: the last id fetched, shown or not */
"if(rcProj&&rcOr)L=L.filter(function(ln){var p=ln.indexOf('|'),q=ln.indexOf('|',p+1);return synHas(ln.slice(p+1,q),rcProj)});"
"if(!rcN&&!L.length&&full)return recall(true);"          /* a page filtered to nothing: the next */
/* no tag match: the value half (findAppend) may still answer; only when both
 * halves are empty does the old empty state render */
"if(!rcN&&!L.length){rcMore=false;await findAppend(g,0);if(g!=viewGen)return;"
"if(!$('vsep')){o.textContent='No results for '+rcQ+(rcProj?' in '+rcProj:'');o.className='empty';$('count').textContent='0 results';if(rcProj)o.appendChild(scopeLine())}return}o.className='';"
/* meta=1 lines are id|keys|value; showing WHY a row matched (its tags) is what
 * makes an OR result readable. */
"L.forEach(function(ln){var p=ln.indexOf('|'),q=ln.indexOf('|',p+1),id=p>=0?ln.slice(0,p):'',ks=q>=0?ln.slice(p+1,q):'',v=q>=0?ln.slice(q+1):ln.slice(p+1);"
"var r=document.createElement('div');r.className='hit';if(id)r.dataset.id=id;"
"var w=valSpan(r,v);"
"var km=document.createElement('div');km.className='meta';km.textContent=ks?metaKeys(ks):'(no tags)';r.appendChild(km);"
"if(id)r.appendChild(rowActions(id,w));o.appendChild(r)});synLine();"
"rcN+=L.length;$('count').textContent=rcN+' result'+(rcN==1?'':'s');"
"if(full){rcMore=true;var b=document.createElement('button');b.id='rcmore';b.className='loadmore';b.textContent='Load more';b.onclick=pageMore;o.appendChild(b);if(rcProj)o.appendChild(scopeLine())}"
"else{rcMore=false;await findAppend(g,rcN)}}"
/* under a project's results: the scope, and the same search once over all
 * items (the chip stays; the next search is inside the project again) */
"function scopeLine(){var s=$('scope');if(!s){s=document.createElement('p');s.id='scope';s.className='scope';"
"s.appendChild(document.createTextNode('Only items tagged '));s.appendChild(document.createElement('b'));s.appendChild(document.createTextNode('. '));"
"var l=document.createElement('button');l.className='link';l.textContent='Search all items';l.onclick=function(){rcAll=true;recall()};s.appendChild(l)}"
"s.querySelector('b').textContent=rcProj+synAlso([rcProj]);return s}"
/* Value-ranked second half (both pages, mirrored): after the tag matches, ask
 * /api/find for records whose VALUE holds the trimmed query and append the
 * ones not already listed (deduped by id) under one separator row. The OR chip
 * governs only the tag half. TAGN is what that half listed; when the value
 * half adds rows the count line names both ("2 results + 1 in the text"). */
"async function findAppend(g,tagN){var o=$('out'),qraw=$('q').value.trim();if(!qraw||$('vsep')){if(rcProj&&!$('vsep'))o.appendChild(scopeLine());return}"
"var t=await(await fetch('/api/find?q='+encodeURIComponent(qraw)+(rcProj?'&key='+encodeURIComponent(rcProj):''))).text();"
"if(g!=viewGen)return;"                                  /* the view moved on: drop it */
"var seen={};[].forEach.call(o.querySelectorAll('.hit'),function(r){if(r.dataset.id)seen[r.dataset.id]=1});"
"var L=t.split('\\n').filter(function(s){return s.length}),added=0;"
"L.forEach(function(ln){var p=ln.indexOf('|'),id=ln.slice(0,p),v=ln.slice(p+1);"
"if(!id||seen[id])return;seen[id]=1;"
/* textTransform pinned: the PWA uppercases .daygroup, and the label must read
 * the same on both pages */
"if(!added){var s=document.createElement('div');s.id='vsep';s.className='daygroup';s.style.textTransform='none';s.textContent='Found in the text';o.appendChild(s)}"
"var r=document.createElement('div');r.className='hit';r.dataset.id=id;"
"var w=valSpan(r,v);"
"r.appendChild(rowActions(id,w));o.appendChild(r);added++});"
"if(added)$('count').textContent=tagN?tagN+' result'+(tagN==1?'':'s')+' + '+added+' in the text':added+' result'+(added==1?'':'s');"
"if(rcProj&&(added||tagN))o.appendChild(scopeLine())}"
/* The row menu, in the app's order: edit text opens the editor in the row, edit
 * tags the sheet, delete hides the row behind Undo. A locked note has no copy
 * and no edit text until it is unlocked, a document not on this device no edit
 * text. Done and Later (GUI.md, "The Due group")
 * appear above edit tags when the row's keys, where known, hold an elapsed due key. */
"function rowActions(id,w,ks){var d=document.createElement('div');d.className='act';"
"var m=document.createElement('button');m.className='actbtn';m.textContent='\\u22EE';m.title='More';m.setAttribute('aria-label','More');m.style.fontSize='1.2rem';"
"var box=document.createElement('span');box.className='actmenu';box.hidden=true;"
"var c=document.createElement('button');c.className='actbtn';c.textContent='copy';c.onclick=function(){var v=w.val;copyText(w.open?w.open.t:v.indexOf('aisdoc:')==0?docText(v):v,c)};box.appendChild(c);"
"var t=document.createElement('button');t.className='actbtn';t.textContent='edit text';t.onclick=function(){box.hidden=true;editVal(w)};box.appendChild(t);"
"var dk=dueKeys(ks);if(dk.length){var dn=document.createElement('button');dn.className='actbtn due';dn.textContent='Done';dn.onclick=function(){dueDone(id,dk)};"
"var lt=document.createElement('button');lt.className='actbtn due';lt.textContent='Later';lt.onclick=function(){dueLater(id,dk,lt)};box.appendChild(dn);box.appendChild(lt)}"
"var e=document.createElement('button');e.className='actbtn';e.textContent='edit tags';e.onclick=function(){openEdit(id)};"
"var x=document.createElement('button');x.className='actbtn del';x.textContent='\\u2715 delete';x.onclick=function(){delRec(id)};"
"box.appendChild(e);box.appendChild(x);m.onclick=function(){var v=w.val,l=v.indexOf('aisc:')==0&&!w.open;c.style.display=l?'none':'';t.style.display=l||v.indexOf('blobs/')==0?'none':'';box.hidden=!box.hidden};"
"d.appendChild(m);d.appendChild(box);return d}"
"async function copyText(t,btn){try{await navigator.clipboard.writeText(t);if(btn){var o=btn.textContent;btn.textContent='copied';setTimeout(function(){btn.textContent=o},1200)}}catch(e){alert('Can\\'t copy here. Select the text and copy it yourself.')}}"
/* Deferred delete + Undo, as in Flutter: hide the row and start a 5 s window
 * (Flutter commits at 4.5 s behind a 4 s snackbar). The
 * engine del() only fires when the window lapses OR another action flushes it --
 * never on Undo, which just re-shows the row (nothing was deleted). */
"var delTimer=null,delCommit=null,delUndoFn=null;"
"function hideToast(){$('toast').hidden=true}"
"function toastClaim(){if(syncFldTimer){clearTimeout(syncFldTimer);syncFldTimer=null}$('toastundo').hidden=false}"
"function delFlush(){if(delTimer){clearTimeout(delTimer);delTimer=null}if(delCommit){var f=delCommit;delCommit=null;delUndoFn=null;f();if(f!==noop&&syncFolderSaved())syncFolderRun(true)}hideToast()}"
"function delRec(id){if(!edSame(id))return;delFlush();toastClaim();$('toast').firstChild.textContent='Deleted';"   /* commit any prior pending delete first */
"var rows=[].slice.call(document.querySelectorAll('.hit[data-id=\"'+id+'\"]'));rows.forEach(function(r){r.style.display='none'});opGone();grpSync();"
"delUndoFn=function(){rows.forEach(function(r){r.style.display=''})};var back=delUndoFn;"
"delCommit=function(){fetch('/api/del?id='+id,{method:'POST'}).catch(function(){back();alert(offMsg)})};"
"$('toast').hidden=false;delTimer=setTimeout(delFlush,5000)}"
"function delUndo(){if(delTimer){clearTimeout(delTimer);delTimer=null}"
"if(delUndoFn){delUndoFn();delUndoFn=null}delCommit=null;hideToast();grpSync()}"
/* Edit tags: a chip editor, computing a minimal +tag/-tag delta on save. */
"var edId=0,edTags=[],edWas='';"
"function edChips(){var c=$('edchips');c.innerHTML='';edTags.forEach(function(t){"
"var s=document.createElement('span');s.className='chip';s.textContent=t;"
"var b=document.createElement('button');b.textContent='\\u00d7';b.onclick=function(){edTags=edTags.filter(function(x){return x!=t});edChips()};"
"s.appendChild(b);c.appendChild(s)})}"
"function edAdd(){normkeys($('edtag').value).split(' ').forEach(function(t){if(t&&edTags.indexOf(t)<0)edTags.push(t)});$('edtag').value='';edChips()}"
"async function openEdit(id){edId=id;"
"var t;try{t=(await(await fetch('/api/keys?id='+id)).text()).trim()}catch(e){alert(offMsg);return}edTags=t?t.split(/\\s+/):[];edWas=edTags.join(' ');edChips();"
"$('edtag').value='';$('edsuggest').innerHTML='';$('editsheet').hidden=false;$('edtag').focus()}"
/* Fails as save() does: a refused tag is caught before sending, a refusal
 * shows the server's sentence, an unreachable server says so, and the sheet
 * stays open with the edits in it every time. */
"async function edSave(){edAdd();"
"for(var i=0;i<edTags.length;i++)if(ulen(edTags[i])>255){alert('One of your tags is too long (max 255 letters, fewer in other alphabets).');return}"
"try{var o=(await(await fetch('/api/keys?id='+edId)).text()).trim(),oa=o?o.split(/\\s+/):[],dl=[];"
"oa.forEach(function(t){if(edTags.indexOf(t)<0)dl.push('-'+t)});edTags.forEach(function(t){if(oa.indexOf(t)<0)dl.push(t)});"
"if(dl.length){var ur=await fetch('/api/update?id='+edId+'&keys='+encodeURIComponent(dl.join(' ')),{method:'POST'});"
"if(!ur.ok){alert((await ur.text()).trim());return}}"
"}catch(e){alert(offMsg);return}"
/* the list reloads now, or once the note that is unlocked or edited closes */
"$('editsheet').hidden=true;var ks=edTags.join(' ');"
"[].forEach.call(document.querySelectorAll('.hit[data-id=\"'+edId+'\"]'),function(r){var m=r.querySelector('.meta'),d=r.dataset;if(!m)return;"
"if(d.keys===undefined)m.textContent=ks?metaKeys(ks):'(no tags)';else m.textContent=metaText(d.tm,d.keys=ks)});refresh()}"
"function parseTL(ln){var a=ln.indexOf('|'),b=ln.indexOf('|',a+1),c=ln.indexOf('|',b+1);"
"return{id:ln.slice(0,a),ts:ln.slice(a+1,b),keys:ln.slice(b+1,c),value:ln.slice(c+1)}}"
"function fmtDay(d){var p=d.split('-'),M=['Jan','Feb','Mar','Apr','May','Jun','Jul','Aug','Sep','Oct','Nov','Dec'];"
"return p[2]+' '+M[(+p[1])-1]+' '+p[0]}"
/* a stored ts (UTC '...Z', or an old local '...' with no zone) -> LOCAL day+time
 * for display. Engine stores UTC; the viewer localizes. */
"function locDT(ts){if(!ts)return null;if(ts.length<=10)return{day:ts,time:''};"
"var d=new Date(ts);if(isNaN(d.getTime()))return null;"
"var p=function(n){return(n<10?'0':'')+n};"
"return{day:d.getFullYear()+'-'+p(d.getMonth()+1)+'-'+p(d.getDate()),time:p(d.getHours())+':'+p(d.getMinutes())}}"
/* one Recent row from a parsed timeline line: the Due group builds its rows here too */
"function metaText(tm,ks){var kk=ks?metaKeys(ks):'(no tags)';return tm&&kk?tm+' \\u00b7 '+kk:tm||kk}"
"function tlRow(r){var lt=locDT(r.ts),row=document.createElement('div');row.className='hit';if(r.id)row.dataset.id=r.id;"
"var w=valSpan(row,r.value);"
"var m=document.createElement('div');m.className='meta';row.dataset.tm=lt&&lt.time?lt.time:'';row.dataset.keys=r.keys||'';"
"m.textContent=metaText(row.dataset.tm,row.dataset.keys);row.appendChild(m);"
"if(r.id)row.appendChild(rowActions(r.id,w,r.keys));return row}"
/* The Due group (GUI.md): /api/due on every fresh Recent load, whatever the chip
 * or the range; absent when nothing is due; five rows, the rest behind "N more
 * due". A key has elapsed when its date, YYYY[-MM[-DD]], is not after the local
 * day cut to the same length: the engine's rule, on the page's clock. */
"function dueToday(){var d=new Date(),p=function(n){return(n<10?'0':'')+n};return d.getFullYear()+'-'+p(d.getMonth()+1)+'-'+p(d.getDate())}"
"function dueKeys(ks){if(!ks)return[];var t=dueToday();return ks.split(' ').filter(function(k){var m=/^due:(\\d{4}(?:-\\d{2}(?:-\\d{2})?)?)$/.exec(k);return !!m&&m[1]<=t.slice(0,m[1].length)})}"
"async function dueRows(){try{return(await(await fetch('/api/due')).text()).split('\\n').filter(function(s){return s.length}).map(parseTL)}catch(e){return[]}}"
"function dueRender(o,R){var old=$('due');if(old&&(old.querySelector('.editing')||opW&&old.contains(opW))){rfW=true;return}if(old)old.remove();if(!R.length)return;"
"var g=document.createElement('div');g.id='due';var h=document.createElement('div');h.className='daygroup';h.textContent='Due';g.appendChild(h);"
"var rest=[];R.forEach(function(r,i){var row=tlRow(r);if(i>=5){row.style.display='none';rest.push(row)}g.appendChild(row)});"
"if(rest.length){var b=document.createElement('button');b.className='loadmore';b.id='duemore';b.textContent=rest.length+' more due';"
"b.onclick=function(){rest.forEach(function(r){r.style.display=''});b.remove()};g.appendChild(b)}"
"o.insertBefore(g,o.firstChild)}"
"async function dueRefresh(){if(view!='timeline')return;var g=viewGen,R=await dueRows();if(g!=viewGen)return;dueRender($('out'),R)}"
"function dueGroupRows(id){return[].filter.call(document.querySelectorAll('#due .hit'),function(r){return r.dataset.id==id})}"
/* the header goes with its last visible row, and comes back with it on Undo */
"function dueTrim(){var g=$('due');if(!g)return;var vis=function(){return[].filter.call(g.querySelectorAll('.hit'),function(r){return r.style.display!='none'}).length};"
"var b=$('duemore');if(!vis()&&b)b.onclick();g.style.display=vis()?'':'none';opGone()}"
/* the same record's other rows: the keys change on their tag line, the two buttons go */
"function dueDrop(id,dk,nk){[].forEach.call(document.querySelectorAll('.hit'),function(r){if(r.dataset.id!=id||r.dataset.keys===undefined||r.parentNode.id=='due')return;"
"var ks=r.dataset.keys.split(' ').filter(function(k){return k&&dk.indexOf(k)<0});if(nk)ks.push(nk);r.dataset.keys=ks.join(' ');"
"var m=r.querySelector('.meta');if(m)m.textContent=metaText(r.dataset.tm,r.dataset.keys);"
"[].forEach.call(r.querySelectorAll('.actbtn.due'),function(b){b.remove()})})}"
/* Done: the delete's deferred-commit window; the detach is sent when it lapses, never on Undo */
"function dueDone(id,dk){if(!edSame(id))return;delFlush();toastClaim();$('toast').firstChild.textContent='Done';"
"var rows=dueGroupRows(id);rows.forEach(function(r){r.style.display='none'});dueTrim();"
"delCommit=function(){fetch('/api/update?id='+id+'&keys='+encodeURIComponent(dk.map(function(k){return'-'+k}).join(' ')),{method:'POST'}).then(function(){dueDrop(id,dk);dueRefresh()}).catch(function(){back();alert(offMsg)})};"
"delUndoFn=function(){rows.forEach(function(r){r.style.display=''});dueTrim()};var back=delUndoFn;"
"$('toast').hidden=false;delTimer=setTimeout(delFlush,5000)}"
/* Later: the button becomes a date input; a chosen day rewrites the key at once */
"function dueLater(id,dk,btn){var i=document.createElement('input');i.type='date';i.className='duedate';btn.replaceWith(i);i.focus();"
"i.onkeydown=function(e){if(e.key==='Escape')i.replaceWith(btn)};"
"i.onchange=async function(){var d=i.value;if(!d||!edSame(id))return;var ks=dk.map(function(k){return'-'+k});ks.push('due:'+d);"
"try{var r=await fetch('/api/update?id='+id+'&keys='+encodeURIComponent(ks.join(' ')),{method:'POST'});if(!r.ok){alert((await r.text()).trim());return}}"
"catch(e){alert('Couldn\\'t reach AIS. Check it is still running, then try again.');return}"
"dueGroupRows(id).forEach(function(r){r.style.display='none'});dueTrim();dueDrop(id,dk,'due:'+d);if(syncFolderSaved())syncFolderRun(true);dueRefresh()}}"
/* paging: each call fetches the `count` records that come after the last row
 * shown (tlBefore, its id); 'more' appends, otherwise it reloads from the newest. */
"async function loadTimeline(more){if(!more){if(!edLeave())return;opLock()}var o=$('out');var g=viewGen;"
"var f=$('tlfrom')?$('tlfrom').value:'',tt=$('tlto')?$('tlto').value:'';"
"if(!more){tlBefore=0;tlDay=null;tlN=0;o.className='';o.innerHTML=''}"
"var u='/api/timeline?count='+tlPage+(tlBefore>0?'&before='+tlBefore:'')+(f?'&from='+f:'')+(tt?'&to='+tt:'')+(proj?'&key='+encodeURIComponent(proj):'');"
"var D=more?[]:await dueRows();"                          /* a fresh load asks what is due first */
"var L=(await(await fetch(u)).text()).split('\\n').filter(function(s){return s.length});"
"if(g!=viewGen)return;"                                  /* the view moved on: drop it */
"var mb=$('tlmore');if(mb)mb.remove();"
"if(!tlN&&!L.length){if(proj&&!f&&!tt){projEnded();return}o.innerHTML=(f||tt)?'<div class=empty><p>Nothing in that range.</p></div>':emptyCTA;$('count').textContent='';dueRender(o,D);return}"
"L.forEach(function(ln){var r=parseTL(ln),lt=locDT(r.ts),d=lt?lt.day:'';"
"if(d!==tlDay){tlDay=d;var h=document.createElement('div');h.className='daygroup';"
"h.textContent=d?fmtDay(d):'(undated)';o.appendChild(h)}"
"o.appendChild(tlRow(r));if(r.id)tlBefore=r.id});"
"if(!more)dueRender(o,D);"
"tlN+=L.length;$('count').textContent=tlN+' item'+(tlN==1?'':'s');"
"if(L.length==tlPage){var b=document.createElement('button');b.id='tlmore';b.className='loadmore';"
"b.textContent='Load more';b.onclick=pageMore;o.appendChild(b)}}"
/* Tags: a fresh load fetches the whole cloud once (busiest first) and `more`
 * appends its next tlPage rows from memory. Every /api/tags call scans the
 * whole index, so the engine is asked once per load, not once per page. */
"async function loadTags(more){var o=$('out');var g=viewGen;"
"if(!more){tgN=0;o.className='';o.innerHTML='';"
"var t=await(await fetch('/api/tags')).text();await synLoad();"
"if(g!=viewGen)return;"                                  /* the view moved on: drop it */
"tgAll=t.split('\\n').filter(function(s){return s.length});"
/* the project's row moves to the top (or is added there, count unknown) */
"if(proj&&tgAll.length){var pi=-1;tgAll.forEach(function(ln,i){if(ln.slice(ln.indexOf('|')+1)==proj)pi=i});"
"tgAll.unshift(pi>=0?tgAll.splice(pi,1)[0]:'|'+proj)}}"
"var L=tgAll.slice(tgN,tgN+tlPage);"
"var mb=$('tgmore');if(mb)mb.remove();"
"if(!tgN&&!L.length){o.innerHTML='<p class=empty>No tags yet.</p>';$('count').textContent='';tgMore=false;return}"
"L.forEach(function(ln){var p=ln.indexOf('|'),c=ln.slice(0,p),k=ln.slice(p+1);"
"var row=document.createElement('div');row.className='tagrow'+(k==proj?' proj':'');"
"var b=document.createElement('button');b.className='taglink';b.textContent=k;"
"if(k==proj)b.insertBefore($('pchip').querySelector('svg').cloneNode(true),b.firstChild);"
"b.onclick=function(){$('q').value=k;setView('recall')};"
"var sn=document.createElement('span');sn.className='tagsyn';sn.textContent=synOf(k).length?'= '+synOf(k).join(', '):'';sn.onclick=b.onclick;"
"var n=document.createElement('span');n.className='tagcount';n.textContent=c;"
/* both tag actions sit behind the row's menu; the delete opens the typed confirm */
"var m=document.createElement('button');m.className='iconbtn tagmenu';m.innerHTML=$('menubtn').innerHTML;"
"m.setAttribute('aria-label','Actions for '+k);m.setAttribute('aria-haspopup','menu');"
"var box=document.createElement('div');box.className='pop';box.setAttribute('role','menu');box.hidden=true;"
/* first: make this tag the project, or leave it; the project is chosen here only */
"var pj=document.createElement('button');pj.setAttribute('role','menuitem');pj.className='projitem';pj.textContent=k==proj?'Leave project':'Make it the project';"
"pj.onclick=function(){closePops();if(k==proj)projLeave();else projSet(k)};"
"var u=document.createElement('button');u.setAttribute('role','menuitem');u.textContent='Remove tag';"
"u.onclick=function(){closePops();untagKey(k)};"
"var x=document.createElement('button');x.setAttribute('role','menuitem');x.className='danger';"
"x.textContent='Delete '+c+' item'+(+c==1?'':'s');"
"x.onclick=function(){closePops();openDelUnder(k)};"
"var sy=document.createElement('button');sy.setAttribute('role','menuitem');sy.textContent='Sync this tag';"
"sy.onclick=function(){closePops();openTagSync(k)};"
"var rn=document.createElement('button');rn.setAttribute('role','menuitem');rn.textContent='Rename tag';"
"rn.onclick=function(){closePops();openRename(k)};"
"var ss=document.createElement('button');ss.setAttribute('role','menuitem');ss.textContent='Synonyms';"
"ss.onclick=function(){closePops();openSyn(k)};"
"box.appendChild(pj);box.appendChild(sy);box.appendChild(ss);box.appendChild(rn);box.appendChild(u);if(c!=='')box.appendChild(x);m.onclick=function(){popToggle(m,box)};"
"row.appendChild(b);row.appendChild(sn);row.appendChild(n);row.appendChild(m);row.appendChild(box);o.appendChild(row)});"
"tgN+=L.length;$('count').textContent=tgN+' tag'+(tgN==1?'':'s');"
"if(tgN<tgAll.length){tgMore=true;var mo=document.createElement('button');mo.id='tgmore';mo.className='loadmore';mo.textContent='Load more';mo.onclick=pageMore;o.appendChild(mo)}else tgMore=false}"
/* The two tag-level operations, opposite in consequence: untag reuses the record
 * delete's deferred-commit + Undo window (nothing has been sent to the engine yet,
 * so the Undo really does undo); delete-under gets a modal with a preview, an escape hatch to untag, and
 * type-to-confirm, because it destroys records that are NOT on this screen -- each
 * also disappears from every other tag it is filed under. */
/* Finds its own row, so both web pages expose the same untagKey(key). */
"function untagKey(k){delFlush();toastClaim();"
"var row=null;"
"[].forEach.call(document.querySelectorAll('.taglink'),function(b){if(b.textContent==k)row=b.parentNode});"
"if(row)row.style.display='none';"
"$('toast').firstChild.textContent=\"Removed tag '\"+k+\"'\";"
"delCommit=function(){fetch('/api/untag?keys='+encodeURIComponent(k),{method:'POST'}).then(function(){if(k==proj){proj='';projStore('');projRender()}if(view=='tags')loadTags()})};"
"delUndoFn=function(){if(row)row.style.display=''};"
"$('toast').hidden=false;delTimer=setTimeout(delFlush,5000)}"
/* Recompute the count and the preview at OPEN time: the row badge can be stale,
 * and a number in a destructive confirmation has to be the number that will go. */
"var dsKey='';"
"async function openDelUnder(k){delFlush();"
"var t=await(await fetch('/api/get?keys='+encodeURIComponent(k))).text();"
"var L=t.split('\\n').filter(function(s){return s.length});"
/* /api/get emits one line per LINK, and a record may hold several, so counting
 * lines over-counts records. Group by id: the number in the destructive copy must
 * be the number that will go. */
"var R=[],seen={};L.forEach(function(ln){var b=ln.indexOf('|');"
"var id=b<0?ln:ln.slice(0,b),v=b<0?ln:ln.slice(b+1);"
"if(seen[id]===undefined){seen[id]=R.length;R.push({v:v,extra:0})}else R[seen[id]].extra++});"
"if(!R.length){$('count').textContent=\"Nothing is filed under '\"+k+\"'\";loadTags();return}"
"dsKey=k;var n=R.length,w=n+' item'+(n==1?'':'s');"
"$('dsbody').textContent='All '+w+\" filed under '\"+k+\"' are deleted, and each disappears from every other tag it is filed under too.\";"
"var ul=$('dsprev');ul.innerHTML='';"
"R.slice(0,10).forEach(function(r){var li=document.createElement('li');"
"li.textContent=r.v+(r.extra?' (+'+r.extra+' more link'+(r.extra==1?'':'s')+' on this item)':'');"
"ul.appendChild(li)});"
"if(n>10){var li=document.createElement('li');li.textContent='... and '+(n-10)+' more. To see them all'+(synOf(key).length?', and those of its synonyms':'')+', tap the tag.';ul.appendChild(li)}"
"$('dsname').value='';$('dsname').placeholder=k;"
"$('dsgo').textContent='Delete '+w;$('dsgo').disabled=true;"
"$('dsheet').hidden=false;$('dsheet').querySelector('.card').focus()}"
"function closeDel(){$('dsheet').hidden=true;dsKey=''}"
/* DELETE ALL THESE ITEMS: the set a tag search matches, to the end of its
 * pages. The ids are taken once, before the confirm, so the number asked about
 * is the number that goes. Items found only by their text are not in the set. */
"var gdPage=500,gd=null,gdPend=false,gdStale=false,gdBusy=Promise.resolve();"
/* two spellings of one tag, as the engine folds a key (key_fold_cp) */
"function foldKey(s){return s.replace(/(^|\\s)\\./g,'$1_').replace(/[\\/\\\\]/g,'_').replace(/[A-Z\\u00C0-\\u012F\\u0131-\\u0239\\u023B-\\u023D\\u023F-\\u024F\\u0370-\\u052F\\u1E00-\\u1E9D\\u1E9F-\\u1EFF]/g,function(c){return c.toLowerCase()})}"
/* the tag matches on screen: the rows above "Found in the text" */
"function grpRows(){var a=[],c=$('out').children,i;"
"for(i=0;i<c.length&&c[i].id!='vsep';i++)if(c[i].classList.contains('hit')&&c[i].dataset.id&&c[i].style.display!='none')a.push(c[i]);"
"return a}"
/* the menu shows for a tag search with two or more items on screen */
"function grpSync(){var n=0,s={};"
"if(view=='recall'&&!gdPend)grpRows().forEach(function(r){if(!s[r.dataset.id]){s[r.dataset.id]=1;n++}});"
"$('grpw').hidden=n<2;if(n<2)$('grpmenu').hidden=true;$('grpsyn').hidden=!tagOne(rcQ);$('grpsyn').textContent='Synonyms of '+rcQ}"
"new MutationObserver(grpSync).observe($('out'),{childList:true});"
"function grpSay(t){if(delTimer)$('count').textContent=t;else note(t)}"
/* one page of a list route, as lines; a refusal or a dead server throws */
"async function grpLines(u){var r=await fetch(u);if(!r.ok)throw 0;return(await r.text()).split('\\n').filter(function(s){return s.length})}"
/* TAG's items newest first (id|ts|keys|value), to the end or until FN says stop */
"async function grpWalk(tag,fn){var before=0;"
"for(;;){var L=await grpLines('/api/timeline?key='+encodeURIComponent(tag)+'&count='+gdPage+(before>0?'&before='+before:''));"
"if(!L.length)return;"
"var last=+L[L.length-1].slice(0,L[L.length-1].indexOf('|'));if(last===before)return;before=last;"
"for(var i=0;i<L.length;i++){var a=L[i].indexOf('|'),b=L[i].indexOf('|',a+1),c=L[i].indexOf('|',b+1);"
"if(fn(L[i].slice(0,a),L[i].slice(b+1,c)))return}}}"
/* The ids come from /api/get without meta=1, which reads no tags at all.
 * The tags come from the timeline of one tag: an all-tags search counts there
 * the items with more tags than it names, an any-tag search inside a project
 * keeps the ids the project's timeline holds. */
"async function grpOpen(){closePops();if(!edLeave())return;delFlush();"
"if(view!='recall'||!rcQ)return;"
"var g=viewGen,q=rcQ,or=rcOr,pj=rcProj,keys=pj&&!or?pj+' '+q:q;"
"var nk=0,ids=[],seen={},m=0,after=0,lost=false,was=$('count').textContent;$('count').textContent='Counting';"
"try{await synLoad();nk=synCount(keys);"
"for(;;){var L=await grpLines('/api/get?syn=1&keys='+encodeURIComponent(keys)+or+'&count='+gdPage+(after>0?'&after='+after:''));"
"if(!L.length)break;"
"var last=+L[L.length-1].slice(0,L[L.length-1].indexOf('|'));if(!(last>after))break;after=last;"
/* one line per link: an item counts once */
"L.forEach(function(ln){var id=ln.slice(0,ln.indexOf('|'));if(!seen[id]){seen[id]=1;ids.push(id)}})}"
"var left=ids.length;"
"if(left&&(!or||pj))await grpWalk(or?pj:keys.split(' ')[0],function(id,ks){if(seen[id]!=1)return false;seen[id]=2;"
"if(!or&&synCount(ks)>nk)m++;return !--left});"
"if(or&&pj)ids=ids.filter(function(id){return seen[id]==2})}catch(e){lost=true}"
"if($('count').textContent=='Counting')$('count').textContent=was;"
"if(lost){grpSay(\"Couldn't reach AIS.\");return}"
/* the view or the search moved on while counting: this set is not the one on screen */
"if(g!=viewGen||view!='recall'||q!=rcQ||or!=rcOr||pj!=rcProj)return;"
"var n=ids.length;if(!n){recall();return}"
"var w=n+' item'+(n==1?'':'s'),tags=q.split(' ').filter(function(k){return k});gd={ids:ids,raw:$('q').value,proj:pj};"
"$('gstitle').textContent='Delete '+w+'?';"
"$('gsbody').textContent='The '+w+' found by '+(or?tags.join(' or ')+(pj?' in '+pj:''):(pj?pj+' ':'')+tags.join(' '))+synAlso(pj?tags.concat(pj):tags)"
"+(n==1?' is':' are')+' deleted here, and on your other devices at the next sync.';"
"$('gsmore').textContent=m==1?'1 of them also has other tags.':m+' of them also have other tags.';$('gsmore').hidden=!m;"
"$('gstext').hidden=!$('vsep');$('gsgo').textContent='Delete '+w;"
"$('gsheet').hidden=false;$('gscancel').focus()}"
"function closeGrp(){$('gsheet').hidden=true;gd=null}"
/* 500 ids a request, one request at a time; gdBusy settles with the last, and
 * a sync waits for it. A view loaded while later requests were still going
 * may list items now gone, so it loads again. */
"function grpCommit(ids){var n=ids.length,i=0,done=0,g=viewGen,end;gdPend=false;gdBusy=new Promise(function(res){end=res});"
"(function next(lost){if(lost||i>=n){if(lost)grpSay(\"Couldn't reach AIS.\");"
"else if(done<n)grpSay(\"Couldn't delete \"+(n-done)+' of '+n+' item'+(n==1?'':'s')+'.');"
"if(n>gdPage&&(gdStale||g!=viewGen))refresh();gdStale=false;end();return}"
"var b=ids.slice(i,i+gdPage).join('\\n');i+=gdPage;"
"fetch('/api/del-ids',{method:'POST',body:b}).then(function(r){if(!r.ok)throw 0;return r.text()})"
".then(function(t){var d=/^deleted (\\d+)/.exec(t);if(d)done+=+d[1];next()},function(){next(true)})})()}"
/* the rows leave at once; the 8 s window is the delete's own toast and timer,
 * and Undo runs the same search again, since nothing was sent */
"function grpGo(){var d=gd;if(!d)return;closeGrp();delFlush();toastClaim();"
"var n=d.ids.length,set={},left=0;d.ids.forEach(function(id){set[id]=1});"
"[].forEach.call($('out').querySelectorAll('.hit'),function(r){if(set[r.dataset.id])r.style.display='none';else if(r.style.display!='none')left++});opGone();"
"var mb=$('rcmore');if(mb)mb.remove();rcMore=false;"
"gdPend=true;grpSync();$('count').textContent=left+' result'+(left==1?'':'s');"
"$('toast').firstChild.textContent='Deleted '+n+' item'+(n==1?'':'s');"
"delCommit=function(){grpCommit(d.ids)};"
"delUndoFn=function(){gdPend=false;$('q').value=d.raw;rcAll=!d.proj&&!!proj;recall()};"
"$('toast').hidden=false;delTimer=setTimeout(delFlush,8000)}"
/* SYNONYMS: tags a search reads as one. syn: a tag of a group -> the whole group. */
"var syn=Object.create(null),ssKey='',ssNew=false,ssAt=0;"      /* no prototype: a tag may be named constructor; ssNew: a change not in the shared folder yet; ssAt: when the crosses were drawn */
"async function synLoad(){var m=Object.create(null);(await grpLines('/api/synonyms')).forEach(function(l){var g=l.split(' ');g.forEach(function(k){m[k]=g})});syn=m}"
"function synOf(k){k=foldKey(k);return(syn[k]||[]).filter(function(o){return o!=k})}"
/* the synonyms of the tags KS that KS does not name, and " (also password, pwd)" */
"function synOthers(ks){var s=Object.create(null);ks.forEach(function(k){synOf(k).forEach(function(o){s[o]=1})});ks.forEach(function(k){delete s[foldKey(k)]});return Object.keys(s).sort()}"
"function synAlso(ks){var o=synOthers(ks);return o.length?' (also '+o.join(', ')+')':''}"
/* above the results of a tag search: whose items are among them */
"function synLine(){var o=synOthers(rcQ.split(' ')),l=$('synline');if(l)l.remove();if(!o.length||!$('out').querySelector('.hit'))return;"
"l=document.createElement('p');l.id='synline';l.className='scope';l.textContent='Also the items tagged '+o.join(', ')+'.';$('out').insertBefore(l,$('out').firstChild)}"
/* whether KEYS hold the tag or a synonym of it */
"function synHas(keys,tag){return keys.split(' ').some(function(k){return k==tag||synOf(tag).indexOf(k)>=0})}"
/* how many tags KEYS names, synonyms and spellings of one counted once */
"function synCount(keys){var s=Object.create(null),n=0;keys.split(' ').forEach(function(k){k=foldKey(k);if(syn[k])k=syn[k][0];if(k&&!s[k]){s[k]=1;n++}});return n}"
"function ssIn(f){return f==foldKey(ssKey)||synOf(ssKey).indexOf(f)>=0}"
"function ssCheck(){var v=$('ssname').value.trim(),one=tagOne(v),f=foldKey(v),same=ssIn(f),t='';"
"if(v&&!one)t='One tag: no space, comma or |, and no leading -.';"
"else if(one&&/^due:\\d{4}(-\\d\\d){0,2}$/i.test(v)){t='A due date has no synonyms.';same=true}"
"else if(one&&!same){t='No item is tagged '+f+' yet.';"
"tgAll.forEach(function(ln){var p=ln.indexOf('|'),c=ln.slice(0,p);if(c!==''&&ln.slice(p+1)==f)t=f+' has '+c+' item'+(+c==1?'':'s')+'.'});"
"if(synOf(f).length)t+=' Its synonyms come too: '+synOf(f).join(', ')+'.'}"
"$('sshelp').textContent=t;$('sshelp').hidden=!t;$('ssadd').disabled=!one||same}"
"function ssChips(){var c=$('sschips');c.innerHTML='';ssAt=Date.now();synOf(ssKey).forEach(function(o){"
"var s=document.createElement('span');s.className='chip';s.textContent=o;"
"var b=document.createElement('button');b.textContent='\\u00d7';b.setAttribute('aria-label','Remove '+o);"
/* a double tap takes one: the next chip has slid under the finger */
"b.onclick=function(){if(Date.now()-ssAt>400)ssSend('/api/del-synonym?keys='+encodeURIComponent(o))};s.appendChild(b);c.appendChild(s)})}"
/* the synonyms as they are now, on the rows and in the sheet if TAG's is open */
"async function ssLoad(k){try{await synLoad()}catch(e){}"
"if(view=='tags')[].forEach.call(document.querySelectorAll('.tagrow'),function(row){var o=synOf(row.querySelector('.taglink').textContent);"
"row.querySelector('.tagsyn').textContent=o.length?'= '+o.join(', '):''});"
"if(ssKey!=k)return false;ssChips();ssCheck();return true}"
"function openSyn(k){delFlush();ssKey=k;$('sstitle').textContent='Synonyms of '+k;"
"$('ssname').value='';$('sssuggest').innerHTML='';ssChips();ssCheck();$('ssheet').hidden=false;"
"if(synOf(k).length)$('ssheet').querySelector('.card').focus();else $('ssname').focus();ssLoad(k);"
"if(view!='tags')grpLines('/api/tags').then(function(L){tgAll=L;if(ssKey==k)ssCheck()},function(){})}"
"function closeSyn(){$('ssheet').hidden=true;ssKey='';ssDone()}"
/* the sheet is closed: the search under it and the shared folder follow a change */
"function ssDone(){if(!ssNew)return;ssNew=false;if(view=='recall'&&rcQ)recall();if(syncFolderSaved())syncFolderRun(true)}"
/* one change, saved at once; the sheet stays open and the rows behind it follow */
"async function ssSend(u,typed){var k=ssKey,t=\"Couldn't reach AIS.\";"
"try{var r=await fetch(u,{method:'POST'});"
"if(!r.ok)t=(await r.text()).trim()=='too many synonyms'?'At most 32 tags can be synonyms.':\"Couldn't save that.\";else{t='';ssNew=true}}catch(e){}"
"if(!t&&ssKey==k&&typed&&$('ssname').value==typed){$('ssname').value='';$('sssuggest').innerHTML=''}"
"if(!await ssLoad(k)){if(t)note(t);if(!ssKey)ssDone();return}"      /* closed before the answer */
"if(t){$('sshelp').textContent=t;$('sshelp').hidden=false}else if(typed)$('ssname').focus();else $('ssheet').querySelector('.card').focus()}"
"function ssAdd(){if($('ssadd').disabled)return;$('ssadd').disabled=true;var v=$('ssname').value;"
"ssSend('/api/synonym?keys='+encodeURIComponent(ssKey)+'&to='+encodeURIComponent(v.trim()),v)}"
/* RENAME TAG: deferred like Remove tag. The row shows the new name at once and
 * the engine hears of it when the window lapses or the user moves on. */
"var rnKey='';"
"function tagOne(s){return !!s&&!/[\\s,|]/.test(s)&&s.charAt(0)!='-'&&ulen(s)<=255}"
"function tagRowOf(k,fold){var row=null;"
"[].forEach.call(document.querySelectorAll('.taglink'),function(b){if(fold?foldKey(b.textContent)==foldKey(k):b.textContent==k)row=b.parentNode});"
"return row}"
"function rnCheck(){var v=$('rsname').value.trim(),one=tagOne(v),same=foldKey(v)==foldKey(rnKey),t='';"
"if(v&&!one)t='One tag: no space, comma or |, and no leading -.';"
"else if(one&&!same)tgAll.forEach(function(ln){var p=ln.indexOf('|'),c=ln.slice(0,p),k=ln.slice(p+1);"
"if(c!==''&&foldKey(k)==foldKey(v))t=k+' already has '+c+' item'+(+c==1?'':'s')+'. The items tagged '+rnKey+' join them.'});"
"if(one&&synOf(rnKey).indexOf(foldKey(v))>=0)t+=(t&&' ')+'A search for '+rnKey+' still finds its items.';"
"$('rshelp').textContent=t;$('rshelp').hidden=!t;$('rsgo').disabled=!one||same}"
"function openRename(k){delFlush();rnKey=k;$('rstitle').textContent='Rename '+k;$('rsname').value=k;rnCheck();"
"$('rsheet').hidden=false;$('rsname').focus();$('rsname').select()}"
"function closeRename(){$('rsheet').hidden=true;rnKey=''}"
"function rnName(row,k){row.querySelector('.taglink').lastChild.textContent=k;row.querySelector('.tagmenu').setAttribute('aria-label','Actions for '+k)}"
"function renameGo(){if($('rsgo').disabled)return;var k=rnKey,nw=$('rsname').value.trim();closeRename();delFlush();toastClaim();"
"var row=tagRowOf(k),other=tagRowOf(nw,true),nk=foldKey(nw);"
/* until the commit the row still acts for the old name: a tap on its name
 * searches the new one, any other tap settles the rename first */
"var trap=function(e){e.stopPropagation();e.preventDefault();if(e.target.closest('.taglink,.tagsyn')){$('q').value=nw;setView('recall')}else delFlush()};"
"if(row){if(other&&other!=row)row.style.display='none';else rnName(row,nk);row.addEventListener('click',trap,true)}"
"$('toast').firstChild.textContent='Renamed '+k+' to '+nw;"
/* the project follows its tag, and returns to the old name when the engine refuses */
"delCommit=function(){if(row)row.removeEventListener('click',trap,true);var was=k==proj;if(was){proj=nk;projStore(nk);projRender()}"
"var bad=function(){if(was&&proj==nk){proj=k;projStore(k);projRender()}"
"Promise.resolve(view=='tags'?loadTags():null).then(function(){grpSay(\"Couldn't rename that tag.\")})};"
"fetch('/api/rename-tag?keys='+encodeURIComponent(k)+'&to='+encodeURIComponent(nw),{method:'POST'})"
".then(function(r){return r.text().then(function(t){if(!r.ok||t.indexOf('renamed')!=0)bad();else if(view=='tags')loadTags()})},bad)};"
"delUndoFn=function(){if(!row)return;row.removeEventListener('click',trap,true);row.style.display='';rnName(row,k)};"
"$('toast').hidden=false;delTimer=setTimeout(delFlush,5000)}"
/* Infinite scroll: near the bottom, pull the next page for whatever view is up.
 * loadingMore serializes fetches so a scroll burst can't double-load a page. */
"function pageMore(){if(loadingMore)return;loadingMore=true;"
"var p=view=='timeline'?loadTimeline(true):view=='recall'?recall(true):loadTags(true);"
"Promise.resolve(p).catch(function(){}).then(function(){loadingMore=false})}"
"window.addEventListener('scroll',function(){"
"if(window.innerHeight+window.scrollY<document.body.scrollHeight-600)return;"
"if(document.querySelector('.loadmore'))pageMore()});"
/* The same view again waits for an edited note; a move to another view or
 * another search asks. */
"function setView(v){if(edDirty()&&v==view&&(v!='recall'||normkeys($('q').value)==rcQ)){rfW=true;return}"
"if(!edLeave())return;rfW=false;opLock();delFlush();view=v;viewGen++;"
"$('grpw').hidden=true;"   /* the results' menu returns with the next tag search */
"[].forEach.call(document.querySelectorAll('#bnav button'),function(b){b.className=(b.dataset.v==v)?'on':''});"
"$('tlrange').hidden=!(v=='timeline'&&dateOpen);dateChip();"   /* the range filters Recent only */
"if(v=='recall'){var q=$('q').value.trim();if(q)recall();"
"else{$('out').innerHTML='<div class=empty><p>'+(proj?'Type tags to search inside '+esc(proj)+'.':'Type tags, then Search.')+'</p>'+addCTA+'</div>';$('out').className='';$('count').textContent=''}}"
"else if(v=='timeline')loadTimeline();else loadTags()}"
/* The tags start empty: a term left in the search box is not a tag the user
 * chose for the new item (issue #2). */
"function openSheet(){$('vk').value='';$('vksuggest').innerHTML='';vkOut=false;projRender();$('enc').checked=false;$('pp').value='';$('pp').hidden=true;if(ppShow)ppToggle();"
"$('pp2').value='';$('pp2').hidden=true;$('ppcaps').hidden=$('ppnote').hidden=true;$('sheet').hidden=false;$('v').focus()}"
"function closeSheet(){$('sheet').hidden=true;$('v').value='';$('pp').value='';$('pp2').value=''}"
/* A sheet with typed text closes only by Cancel or Save: a stray click past
 * the card, or an Escape, must not throw a draft away. */
"function addUntouched(){return !$('v').value&&!$('vk').value&&!$('pp').value&&!$('pp2').value}"
"function editUntouched(){return edTags.join(' ')===edWas&&!$('edtag').value}"
"async function save(){var v=$('v').value.trim();if(!v){alert('Type something first.');return}var k=normkeys($('vk').value);"
/* the project's chip is one of the tags unless its cross was tapped; typed by
 * hand it counts once */
"if(proj&&!vkOut&&foldKey(k).split(' ').indexOf(proj)<0)k=(proj+' '+k).trim();"
"if(v.indexOf('\\0')>=0){alert(nulMsg);return}"
"var enc=$('enc').checked,pp=$('pp').value,pp2=$('pp2').value;"
"if(enc&&!pp){alert('Enter a password to lock it.');return}"
/* exact match, no trimming: a stray space would encrypt under a password the
 * user cannot retype, and a lost password cannot be recovered */
"if(enc&&pp!==pp2){alert('The passwords don\\'t match.');return}"
/* The engine's limits, checked here in the app's words (add_validation.dart)
 * so both front-ends refuse alike: a tag is a posting file name of at most 255
 * BYTES, and a locked note must seal into the server's 8 KB buffer, which
 * 6000 bytes of text fit (AIS_SECRET_INLINE_MAX). The sentences count letters
 * and say the byte unit costs other alphabets, since "6000 characters" refused
 * a 3001-letter Cyrillic note. */
"var ks=k.split(' ');for(var i=0;i<ks.length;i++)if(ulen(ks[i])>255){alert('One of your tags is too long (max 255 letters, fewer in other alphabets).');return}"
"if(enc&&ulen(v)>6000){alert(lockMsg);return}"
/* On a failed or unreachable put, tell the user and KEEP the sheet so they can
 * retry: never a stuck, silent modal. A 413 carries the server's own sentence
 * about what was refused; any other failure says which of the two it was,
 * since "check AIS is running" at a server that answered sends the user to
 * restart a program that works. */
"var r,rt;try{r=await fetch('/api/put?keys='+encodeURIComponent(k)+(enc?'&enc=1':''),{method:'POST',body:enc?(pp+'\\n'+v):v});"
"rt=await r.text()}catch(e){alert('Couldn\\'t reach AIS. Check it is still running, then try again.');return}"
"if(r.status==413){alert(rt.trim());return}"
"if(!r.ok){alert('AIS did not save it (error '+r.status+'). Your text is still here: copy it somewhere safe, then restart AIS.');return}"
"closeSheet();setView('timeline');"
/* same text, same record: the reply says the save merged (restamped to today,
 * keys attached); silence here reads as the first note vanishing. The toast is
 * skipped while a delete's Undo owns it. */
"if(rt.indexOf('merged')==0)note('Already saved. Moved to today.');"
"else if(proj&&vkOut){try{await synLoad()}catch(e){}if(!synHas(foldKey(k),proj))note('Saved outside '+proj)}"
"if(syncFolderSaved())syncFolderRun(true)}"
/* Tag autocomplete (Flutter parity): up to 6 existing tags beginning with the
 * token being typed, busiest first and case-insensitive, as
 * /api/tags?prefix=&count=6 returns them; the engine reads only the index
 * shard the prefix lives in. Tokens split on spaces/commas; an empty token
 * suggests nothing. The fetch waits for 100 ms without typing, so fast typing
 * asks once, for the final prefix. A tap completes the token plus a trailing
 * space and keeps focus on the field (mousedown preventDefault); DONE runs
 * after it (the search field re-runs the search, the sheet fields just keep
 * typing). */
"function tagToken(s){var i=Math.max(s.lastIndexOf(' '),s.lastIndexOf(','));return i<0?s:s.slice(i+1)}"
"async function suggestTags(inp,row,done,skip){var tok=tagToken(inp.value);row.innerHTML='';if(!tok)return;"
"var t=await(await fetch('/api/tags?prefix='+encodeURIComponent(tok)+'&count=6')).text();"
"if(tagToken(inp.value)!=tok)return;"                    /* typed on: stale */
"row.innerHTML='';"
"t.split('\\n').forEach(function(ln){var k=ln.slice(ln.indexOf('|')+1);if(!ln||skip&&skip(k))return;"
"var b=document.createElement('button');b.type='button';b.className='chip';b.textContent=k;"
"b.onmousedown=function(e){e.preventDefault()};"         /* the field keeps focus */
"b.onclick=function(){var v=inp.value;inp.value=v.slice(0,v.length-tagToken(v).length)+k+' ';"
"row.innerHTML='';inp.focus();if(done)done()};"
"row.appendChild(b)})}"
"function wireSuggest(id,rowid,done,skip){var i=$(id),r=$(rowid),w=0;"
"i.addEventListener('input',function(){r.innerHTML='';clearTimeout(w);"   /* no chip for the old token */
"w=setTimeout(function(){suggestTags(i,r,done,skip)},100)})}"
"wireSuggest('q','qsuggest',function(){setView('recall')});"   /* completing = searching */
"wireSuggest('vk','vksuggest',null);"
"wireSuggest('edtag','edsuggest',null);"
"wireSuggest('ssname','sssuggest',function(){ssCheck();ssAdd()},ssIn);"   /* a tap adds it */
"$('q').addEventListener('keydown',function(e){if(e.key=='Enter')setView('recall')});"
"$('seg-recall').onclick=function(){setView('recall')};"
"[].forEach.call(document.querySelectorAll('#bnav button'),function(b){b.onclick=function(){setView(b.dataset.v)}});"
"var rgWas=['',''];$('tlfrom').onchange=$('tlto').onchange=function(){if(!edLeave()){$('tlfrom').value=rgWas[0];$('tlto').value=rgWas[1];return}"
"rgWas=[$('tlfrom').value,$('tlto').value];dateChip();loadTimeline()};"
/* no setView here: that would commit a delete still inside its Undo window */
"$('tlclear').onclick=function(){if(!edLeave())return;$('tlfrom').value='';$('tlto').value='';rgWas=['',''];dateOpen=false;$('tlrange').hidden=true;dateChip();loadTimeline()};"
"$('datebtn').onclick=function(){dateOpen=!dateOpen;$('tlrange').hidden=!dateOpen;dateChip()};"
"$('anyk').onclick=function(){if(!edLeave())return;this.setAttribute('aria-pressed',anyTag()?'false':'true');if($('q').value.trim())recall()};"
/* above the version line, how many items the library holds, read when the menu opens */
"function cntLoad(){fetch('/api/stats').then(function(r){return r.text()}).then(function(t){var m=/^records: (\\d+)$/m.exec(t);if(!m)return;"
"$('cnt').textContent=nItems(+m[1])+' in this library';$('cnt').hidden=false}).catch(noop)}"
"$('menubtn').onclick=function(){popToggle(this,$('menu'));cntLoad()};"
"$('menu').onclick=function(){closePops()};"
"document.addEventListener('click',function(e){[].forEach.call(document.querySelectorAll('.pop'),function(p){if(!p.hidden&&!p.parentNode.contains(e.target))p.hidden=true})});"
"$('addbtn').onclick=openSheet;$('cancel').onclick=closeSheet;$('save').onclick=save;"
"$('pname').onclick=function(){popToggle($('pname'),$('pmenu'))};$('pmenu').onclick=function(){closePops()};"
"$('pswitch').onclick=function(){setView('tags')};$('pleave').onclick=projLeave;$('pleave2').onclick=projLeave;"
"$('vkout').onclick=function(){vkOut=true;$('vkchip').hidden=true;$('vk').focus()};"
/* a desktop keyboard: Backspace in the empty field selects the chip, a second
 * removes it (a mail client's recipient field) */
"function chipKeys(inp,chip,act){inp.addEventListener('keydown',function(e){"
"if(e.key=='Backspace'&&!inp.value&&!chip.hidden){e.preventDefault();if(chip.classList.contains('sel')){chip.classList.remove('sel');act()}else chip.classList.add('sel');return}"
"chip.classList.remove('sel')});inp.addEventListener('blur',function(){chip.classList.remove('sel')})}"
"chipKeys($('q'),$('pchip'),projLeave);chipKeys($('vk'),$('vkchip'),function(){vkOut=true;$('vkchip').hidden=true});"
"$('toastundo').onclick=delUndo;"
"$('dscancel').onclick=closeDel;"
/* A dialog closes on a click on its dimmed backdrop, and only when the press
 * started there too: a drag-select that starts in a field and ends past the
 * card makes the browser fire the click on the backdrop, their common
 * ancestor, and that once closed the Add sheet mid-edit (issue #3). */
"function backdrop(id,close){var s=$(id),down=false;"
"s.addEventListener('pointerdown',function(e){down=e.target===s});"
"s.addEventListener('click',function(e){if(down&&e.target===s)close();down=false})}"
"backdrop('dsheet',closeDel);"
"$('dskeep').onclick=function(){var k=dsKey;closeDel();untagKey(k)};"
"$('dsname').oninput=function(){$('dsgo').disabled=this.value.trim()!==dsKey};"
"$('dsgo').onclick=async function(){if(this.disabled)return;var k=dsKey;closeDel();"
"var r=await(await fetch('/api/del-under?keys='+encodeURIComponent(k),{method:'POST'})).text();"
"var m=+(r.match(/\\d+/)||[0])[0];$('count').textContent='Deleted '+m+' item'+(m==1?'':'s');"
"if(k==proj){proj='';projStore('');projRender()}loadTags()};"
"$('grpbtn').onclick=function(){popToggle(this,$('grpmenu'))};$('grpdel').onclick=grpOpen;$('grpsyn').onclick=function(){closePops();if(edLeave())openSyn(rcQ)};"
"$('gscancel').onclick=closeGrp;$('gsgo').onclick=grpGo;backdrop('gsheet',closeGrp);"
"$('rscancel').onclick=closeRename;$('rsgo').onclick=renameGo;backdrop('rsheet',closeRename);"
"$('ssclose').onclick=closeSyn;$('ssadd').onclick=ssAdd;backdrop('ssheet',closeSyn);"
"$('ssname').addEventListener('input',ssCheck);$('ssname').addEventListener('keydown',function(e){if(e.key=='Enter')ssAdd()});"
"$('rsname').oninput=rnCheck;$('rsname').onkeydown=function(e){if(e.key=='Enter')renameGo()};"
"document.addEventListener('keydown',function(e){if(e.key!='Escape')return;if(!$('gsheet').hidden)closeGrp();if(!$('rsheet').hidden)closeRename();if(!$('ssheet').hidden)closeSyn()});"
"document.addEventListener('keydown',function(e){if(e.key!='Escape')return;closePops();if(!$('dsheet').hidden)closeDel();else if(!$('storesheet').hidden)$('storesheet').hidden=true;"
"else if(!$('editsheet').hidden){if(editUntouched())$('editsheet').hidden=true}"
"else if(!$('sheet').hidden){if(addUntouched())closeSheet()}});"
"$('edcancel').onclick=function(){$('editsheet').hidden=true};$('edsave').onclick=edSave;"
"$('edtag').addEventListener('keydown',function(e){if(e.key=='Enter'||e.key==','){e.preventDefault();edAdd()}});"
"$('edtag').addEventListener('blur',edAdd);"
/* The due date helper (GUI.md): showPicker() where it exists, else the date
 * input is revealed beside the field as Later does; a chosen day goes to PUT,
 * a cancelled picker fires no change */
"function calWire(btn,d,inp,put){btn.onmousedown=function(e){e.preventDefault()};"   /* the field keeps focus */
"btn.onclick=function(){d.value='';if(d.showPicker){try{d.showPicker();return}catch(e){}}d.classList.add('open');d.focus()};"
"d.onchange=function(){d.classList.remove('open');if(d.value)put(d.value)};d.onblur=function(){d.classList.remove('open')};"
"d.onkeydown=function(e){if(e.key==='Escape'){e.stopPropagation();d.classList.remove('open');inp.focus()}}}"
"calWire($('vkcal'),$('vkdate'),$('vk'),function(day){$('vk').value=withDueTag($('vk').value,day);$('vk').focus()});"
/* the chips and the typed text, recommitted through edAdd as a typed token is */
"calWire($('edcal'),$('eddate'),$('edtag'),function(day){$('edtag').value=withDueTag(edTags.join(' ')+' '+$('edtag').value,day);edTags=[];edAdd();$('edtag').focus()});"
"backdrop('editsheet',function(){if(editUntouched())$('editsheet').hidden=true});"
"$('enc').onchange=function(){$('ppcaps').hidden=true;$('pp').hidden=$('pp2').hidden=$('ppnote').hidden=!$('enc').checked;"
"if($('enc').checked)$('pp').focus()};"
/* one state for both fields: either Show reveals both, as the app's eyes do;
 * a new sheet starts hidden again */
"var ppShow=false;function ppToggle(){ppShow=!ppShow;$('pp').type=$('pp2').type=ppShow?'text':'password';"
"[].forEach.call(document.querySelectorAll('#sheet .eye'),function(b){b.textContent=ppShow?'Hide':'Show';b.setAttribute('aria-label',ppShow?'Hide passwords':'Show passwords')})}"
"[].forEach.call(document.querySelectorAll('#sheet .eye'),function(b){b.onclick=ppToggle});capsWatch($('pp'),$('ppcaps'));capsWatch($('pp2'),$('ppcaps'));"
"backdrop('sheet',function(){if(addUntouched())closeSheet()});"
/* the library path is shown only here, in the Switch library dialog. A field,
 * not prompt(): prompt() is silently disabled in installed-PWA and app windows. */
"async function changeStore(){var cur=(await(await fetch('/api/where')).text()).trim();"
"$('store').textContent=cur;$('storepath').value=cur;$('storesheet').hidden=false;$('storepath').focus()}"
"async function storeApply(){var d=$('storepath').value.trim();if(!d||!edLeave())return;"
"var r=await fetch('/api/store',{method:'POST',body:d});"
"if(r.ok){$('storesheet').hidden=true;$('q').value='';await libLoad();setView('timeline')}"
"else{alert('No AIS library in that folder.')}}"
/* Reclaim deleted records: with no CLI on a phone the store would grow forever and
 * deleted records' tags would linger in the index. The second, privacy question is
 * asked separately: forgetting is the one choice here another device can undo. */
"async function cleanUp(){"
"var st=await(await fetch('/api/stats')).text();"
"var d=(st.match(/deleted:\\s*(\\d+)/)||[0,'0'])[1];"
"if(d=='0'){$('count').textContent='Nothing to free up';return}"
"if(!confirm('Free the space used by '+d+' deleted item'+(d=='1'?'':'s')+'?'))return;"
"var f=confirm('Also erase the record of what you deleted? Sync your other devices first, or they may bring those items back.\\n\\nOK: erase. Cancel: keep.');"
"var r=await(await fetch('/api/compact'+(f?'?forget=1':''),{method:'POST'})).text();"
"$('count').textContent=r.trim()=='cleaned and forgotten'?'Space freed, record erased':'Space freed';"
"setView(view)}"
"$('cleanbtn').onclick=cleanUp;"
"$('storebtn').onclick=changeStore;$('storeok').onclick=storeApply;"
"$('storecancel').onclick=function(){$('storesheet').hidden=true};"
"backdrop('storesheet',function(){$('storesheet').hidden=true});"
"$('storepath').onkeydown=function(e){if(e.key==='Enter')storeApply()};"
/* #tags / #recall / #timeline opens that view directly, so a view is linkable
 * (and reachable by a screenshot or a UI test, which cannot click before load). */
"var h=(location.hash||'').slice(1);"
/* the project is kept under the library's path, so the path comes first */
"async function libLoad(){try{lib=(await(await fetch('/api/where')).text()).trim()}catch(e){lib=''}projLoad()}"
/* the menu ends with the version line: the numbers a bug report needs, as the app's About has them */
"fetch('/api/version').then(function(r){return r.text()}).then(function(t){t=t.trim();if(t){$('ver').textContent=t.split('\\n').join(' · ');$('ver').hidden=false}}).catch(noop);"
"libLoad().then(function(){setView(h=='tags'||h=='recall'||h=='timeline'?h:'timeline');"   /* else open on content, not a blank search */
"if(h=='sync')openSync();if(h=='add')openSheet()});"            /* #sync, #add: a sheet, for a screenshot or a UI test */
/* ---- Sync (Host / Join), mirroring the mobile Sync feature ---------------
 * qrGen: a small pure-JS byte-mode QR encoder (ECC level L, mask 0, versions 1-5)
 * so a phone can scan the url+token with no server-side or network dependency.
 * Returns a matrix of 0/1 modules. Capped at v5 (<=106 bytes): v6+ needs multi-block
 * ECC interleaving and version-info bits, unimplemented here, so a larger payload
 * throws and qrDraw shows "(QR unavailable)" rather than painting a silently
 * unscannable code. The pairing payload is ~78 bytes max (dotted-quad host + 32-hex
 * token), well within v5. */
"function qrGen(s){var EXP=new Array(512),LOG=new Array(256),x=1,i;"
"for(i=0;i<255;i++){EXP[i]=x;LOG[x]=i;x<<=1;if(x&256)x^=285}"
"for(i=255;i<512;i++)EXP[i]=EXP[i-255];"
"function mul(a,b){return(a===0||b===0)?0:EXP[LOG[a]+LOG[b]]}"
"function rsGen(n){var g=[1],j;for(i=0;i<n;i++){var ng=new Array(g.length+1).fill(0);"
"for(j=0;j<g.length;j++){ng[j]^=mul(g[j],EXP[i]);ng[j+1]^=g[j]}g=ng}return g}"
"var CAP=[[19,7],[34,10],[55,15],[80,20],[108,26]];"
"var bytes=[];for(i=0;i<s.length;i++)bytes.push(s.charCodeAt(i)&255);"
"var ver=-1,dataCW=0,eccCW=0;"
"for(i=0;i<CAP.length;i++){var cw=CAP[i][0];"
"if(4+8+8*bytes.length<=cw*8){ver=i+1;dataCW=cw;eccCW=CAP[i][1];break}}"
"if(ver<0)throw'payload too big';"
"var bits=[];function put(v,n){for(var b=n-1;b>=0;b--)bits.push((v>>b)&1)}"
"put(4,4);put(bytes.length,8);for(i=0;i<bytes.length;i++)put(bytes[i],8);"
"var cap=dataCW*8;var t=Math.min(4,cap-bits.length);for(i=0;i<t;i++)bits.push(0);"
"while(bits.length%8!==0)bits.push(0);"
"var data=[];for(i=0;i<bits.length;i+=8){var v=0;for(var j=0;j<8;j++)v=(v<<1)|bits[i+j];data.push(v)}"
"var pad=[236,17],pi=0;while(data.length<dataCW){data.push(pad[pi&1]);pi++}"
"var gen=rsGen(eccCW),ecc=new Array(eccCW).fill(0);"
"for(i=0;i<data.length;i++){var f=data[i]^ecc[0];ecc.shift();ecc.push(0);"
"if(f!==0)for(var j=0;j<eccCW;j++)ecc[j]^=mul(gen[eccCW-1-j],f)}"
"var all=data.concat(ecc);"
"var size=17+4*ver,m=[],used=[];for(i=0;i<size;i++){m.push(new Array(size).fill(0));used.push(new Array(size).fill(0))}"
"function set(r,c,v){m[r][c]=v?1:0;used[r][c]=1}"
"function finder(r,c){for(var dr=-1;dr<=7;dr++)for(var dc=-1;dc<=7;dc++){var rr=r+dr,cc=c+dc;"
"if(rr<0||cc<0||rr>=size||cc>=size)continue;"
"var on=(dr>=0&&dr<=6&&(dc===0||dc===6))||(dc>=0&&dc<=6&&(dr===0||dr===6))||(dr>=2&&dr<=4&&dc>=2&&dc<=4);"
"set(rr,cc,on?1:0)}}"
"finder(0,0);finder(0,size-7);finder(size-7,0);"
"for(i=8;i<size-8;i++){if(!used[6][i])set(6,i,(i%2===0)?1:0);if(!used[i][6])set(i,6,(i%2===0)?1:0)}"
"var AL=[[],[],[6,18],[6,22],[6,26],[6,30],[6,34],[6,22,38],[6,24,42],[6,26,46],[6,28,50]];"
"var al=AL[ver];for(var a=0;a<al.length;a++)for(var b=0;b<al.length;b++){var r=al[a],c=al[b];"
"if(used[r][c])continue;for(var dr=-2;dr<=2;dr++)for(var dc=-2;dc<=2;dc++){var on=(Math.abs(dr)===2||Math.abs(dc)===2||(dr===0&&dc===0));set(r+dr,c+dc,on?1:0)}}"
"set(size-8,8,1);"
"for(i=0;i<9;i++){if(!used[8][i])used[8][i]=2;if(!used[i][8])used[i][8]=2}"
"for(i=0;i<8;i++){used[8][size-1-i]=2;used[size-1-i][8]=2}"
"if(ver>=7){for(var vr=0;vr<6;vr++)for(var vc=0;vc<3;vc++){used[vr][size-11+vc]=2;used[size-11+vc][vr]=2}}"
"var idx=0,dir=-1,col;"
"for(col=size-1;col>0;col-=2){if(col===6)col--;"
"for(var t2=0;t2<size;t2++){var row=(dir<0)?(size-1-t2):t2;"
"for(var q=0;q<2;q++){var cc=col-q;"
"if(used[row][cc])continue;"
"var bit=(idx<all.length*8)?((all[idx>>3]>>(7-(idx&7)))&1):0;idx++;"
"if(((row+cc)%2)===0)bit^=1;"
"set(row,cc,bit)}}dir=-dir}"
"var fmt=0x77c4,fb=[];for(i=14;i>=0;i--)fb.push((fmt>>i)&1);"
"var fp1=[[8,0],[8,1],[8,2],[8,3],[8,4],[8,5],[8,7],[8,8],[7,8],[5,8],[4,8],[3,8],[2,8],[1,8],[0,8]];"
"for(i=0;i<15;i++)m[fp1[i][0]][fp1[i][1]]=fb[i];"
"var fp2=[[size-1,8],[size-2,8],[size-3,8],[size-4,8],[size-5,8],[size-6,8],[size-7,8],[8,size-8],[8,size-7],[8,size-6],[8,size-5],[8,size-4],[8,size-3],[8,size-2],[8,size-1]];"
"for(i=0;i<15;i++)m[fp2[i][0]][fp2[i][1]]=fb[i];return m}"
/* qrDraw: paint the matrix into EL as a crisp canvas with a 4-module quiet zone. */
"function qrDraw(el,text){el.innerHTML='';try{var M=qrGen(text),n=M.length,q=4,sc=6,px=(n+2*q)*sc;"
"var cv=document.createElement('canvas');cv.width=px;cv.height=px;cv.style.width=px+'px';cv.style.height=px+'px';"
"var g=cv.getContext('2d');g.fillStyle='#fff';g.fillRect(0,0,px,px);g.fillStyle='#000';"
"for(var r=0;r<n;r++)for(var c=0;c<n;c++)if(M[r][c])g.fillRect((c+q)*sc,(r+q)*sc,sc,sc);"
"el.appendChild(cv)}catch(e){el.textContent='(QR unavailable)'}}"
/* the Sync sheet: a role picker, then a Host pane (address+token+QR, polling) or
 * a Join pane (address+token inputs). Both converge (the bidir exchange). */
/* syncTag: '' for the whole index, else the one tag this sheet is syncing. Set by
 * the tag pane only, cleared whenever the sheet opens, so the two original
 * buttons can never run a tag sync and the tag pane never a whole one. */
"var syncPoll=null,hostUrl='',hostTok='',hostTag='',syncTag='';"
"function pickShow(on){$('syncpick').style.display=on?'flex':'none';$('syncfile').style.display=on?'block':'none';$('synctagpick').style.display=on?'block':'none'}"
"var HOSTINTRO='Scan with the phone\\'s camera, or on the other device choose Scan or type a code and enter:',"
"JOINHELP='On the other device, choose Show a code. Type its address and code here.';"
"function openSync(){syncTag='';pickShow(true);$('synctag').hidden=true;$('synchost').hidden=true;$('syncjoin').hidden=true;$('getais').hidden=true;"
"$('hosttagline').hidden=true;$('jointagline').hidden=true;$('synctitle').textContent='Sync & backup';"
"$('hostintro').textContent=HOSTINTRO;$('joinhelp').textContent=JOINHELP;$('syncsheet').hidden=false}"
/* README's Download section: every store and the desktop builds on one page */
"var GETURL='https://github.com/Anode1/ais#download';"
"function openGet(){pickShow(false);$('getais').hidden=false;$('synctitle').textContent='Get AIS on the other device';"
"$('getlink').href=GETURL;$('getlink').textContent=GETURL;qrDraw($('getqr'),GETURL)}"
/* the engine's rule (ais_scope_key_ok), for the message under the field; the
 * server refuses the same tags whatever the page thinks */
"function tagOk(t){return !!t&&!/[\\s,|]/.test(t)&&t.charAt(0)!='-'&&!/^due:/i.test(t)}"
"function nItems(n){return n==1?'1 item':n+' items'}"
"function lockedLine(l){return l>0?'\\n\\n'+(l==1?'1 locked item stays here.':l+' locked items stay here.'):''}"
"var TAGONLY=' They arrive tagged ',TAGREST=' only; other tags stay where they are. Nothing is deleted on either device.';"
"function tagHostText(t,c){return 'Sync '+t+'?\\n\\n'+(c[0]>0?nItems(c[0])+' tagged '+t+(c[0]==1?' goes':' go')+' to the other device, and its items tagged '+t+' come here.'+TAGONLY+t+TAGREST+' This is one round: an item crossed off here later is not removed there.'"
":'You have no items tagged '+t+', so nothing goes from here. The other device\\'s items tagged '+t+' come here, tagged '+t+' only. Nothing is deleted on either device.')+(synOf(t).length?'\\n\\nThe items tagged '+synOf(t).join(', ')+' stay here.':'')+lockedLine(c[1])}"
/* the pages join by typing only, so the sentence is the typed one: the tag is
 * what THIS person typed, and the other device has to be showing the same */
"function tagJoinText(t,c,url){return 'Sync one tag?\\n\\nYou typed the tag '+t+'; the other device ('+url.replace(/^https?:\\/\\//,'')+') must show the same tag. Its items tagged '+t+' come here'"
"+(c[0]>0?', and your '+nItems(c[0])+' tagged '+t+(c[0]==1?' goes':' go')+' there.'+TAGONLY+t+TAGREST:', tagged '+t+' only. You have no items tagged '+t+', so nothing goes from here. Nothing is deleted on either device.')+lockedLine(c[1])}"
"function tagDone(t,p){var g=+p[3]||0;return 'Synced '+t+'. '+(+p[2]||0)+' arrived, '+(g?g+' of yours gained the tag, ':'')+(+p[1]||0)+' sent. Nothing was deleted.'}"
"function farText(url,t){return url+' is not an address on a home or office network. Syncing sends '+(t?'your items tagged '+t:'everything you saved')+' to that computer.\\n\\nSync anyway?'}"
"async function tagCount(t){var r=await fetch('/api/tag-count?tag='+encodeURIComponent(t));if(!r.ok)return null;var p=(await r.text()).trim().split(' ');return [+p[0]||0,+p[1]||0]}"
/* filled in only when it came from a tag's row: the project is not offered, a
 * work tag one tap from someone else's device */
"function openTagSync(t){openSync();pickShow(false);$('synctag').hidden=false;$('stag').value=t||'';$('stagmsg').textContent='';$('stag').focus()}"
"async function tagGo(host){var t=$('stag').value.trim();if(!t){$('stagmsg').textContent='';return}"
"var c=tagOk(t)?await tagCount(t):null;"
"if(!c){$('stagmsg').textContent='One tag of at most 255 bytes: no space, comma or |, no leading -, and not a due: tag.';return}"
"$('stagmsg').textContent='';try{await synLoad()}catch(e){}if(host&&!confirm(tagHostText(t,c)))return;"
"syncTag=t;$('synctag').hidden=true;if(host)syncHost();else syncJoinPane()}"
"function closeSync(){$('syncsheet').hidden=true;if(syncPoll){clearInterval(syncPoll);syncPoll=null}}"
/* A code on screen is an invitation to scan it, so it is there only while it still
 * works: drawn when a host starts, wiped the moment that host is spent. */
"function hostLink(url,tok,tag){return 'ais://'+(tag?'tag':'sync')+'?host='+encodeURIComponent(url.split('://')[1])+'&token='+tok+(tag?'&tag='+encodeURIComponent(tag):'')}"
"function hostShow(url,tok,tag){hostUrl=url;hostTok=tok;hostTag=tag||'';$('hostaddr').textContent=url;$('hosttok').textContent='code: '+tok;"
"$('hosttag').textContent=hostTag?'tag: '+hostTag:'';$('hosttagline').hidden=!hostTag;"
"if(hostTag){$('synctitle').textContent='Sync '+hostTag;"
"$('hostintro').textContent='Scan with the phone\\'s camera, or on the other device choose Sync one tag, type '+hostTag+', then Type the code, and enter:'}"
"$('hosttagline').textContent=hostTag?'Only the items tagged '+hostTag+'. Nothing is deleted.':'';"
"qrDraw($('qr'),hostLink(url,tok,hostTag))}"
"function hostClear(){hostUrl='';hostTok='';hostTag='';$('hostaddr').textContent='';$('hosttok').textContent='';$('hosttag').textContent='';$('hosttagline').hidden=true;$('qr').innerHTML=''}"
"async function syncHost(){pickShow(false);$('synchost').hidden=false;"
"$('hoststatus').textContent='Starting...';"
"delFlush();await gdBusy;"   /* a pending Undo settles before anything is sent */
"var r=await fetch('/api/sync/host'+(syncTag?'?tag='+encodeURIComponent(syncTag):''),{method:'POST'});"
/* Refused means the host started a moment ago is still waiting, and ITS code is
 * still good: show that one rather than a dead one, or nothing. */
"if(r.status!=409&&!r.ok){hostClear();$('hoststatus').textContent='Couldn\\'t start a sync. Try again in a moment.';return}"
"if(!r.ok){var w=(await(await fetch('/api/sync/status')).text()).trim();"
"if(w=='waiting'&&hostUrl&&hostTag==syncTag){hostShow(hostUrl,hostTok,hostTag);$('hoststatus').textContent='This code is still waiting. Scan it.';hostPoll();return}"
"hostClear();$('hoststatus').textContent='A sync started here a moment ago is still running. Let it finish, then press Show a code again.';return}"
"var t=(await r.text()).split('\\n');hostShow(t[0],t[1],syncTag);"
"$('hoststatus').textContent='Waiting for the other device...';hostPoll()}"
"function hostPoll(){if(syncPoll)clearInterval(syncPoll);"
"syncPoll=setInterval(async function(){var s=(await(await fetch('/api/sync/status')).text()).trim();"
"if(s=='waiting')return;clearInterval(syncPoll);syncPoll=null;var ht=hostTag;hostClear();"
"if(ht&&s.indexOf('synced')==0){$('hoststatus').textContent=tagDone(ht,s.split(' '));refresh()}"
"else if(ht&&s=='timeout'){$('hoststatus').textContent='No device joined. The other device needs the same tag and the code shown here.'}"
"else if(s=='synced'){$('hoststatus').textContent='Synced. Both devices now have the same items.';refresh()}"
"else if(s=='half'){$('hoststatus').textContent='Half done. Nothing was lost. Sync again to finish.';refresh()}"
"else if(s=='again'){$('hoststatus').textContent='Almost done. Sync once more to finish.';refresh()}"
"else{$('hoststatus').textContent='That code expired before anyone joined. Press Show a code again for a fresh one.'}},1500)}"
"function syncJoinPane(){pickShow(false);$('syncjoin').hidden=false;$('joinstatus').textContent='';"
"$('jointagline').hidden=!syncTag;$('jointagline').textContent=syncTag?'Type the code for '+syncTag:'';"
"if(syncTag){$('synctitle').textContent='Sync '+syncTag;"
"$('joinhelp').textContent='On the other device, choose Sync one tag, type '+syncTag+' and Show a code. Type its address and code here.'}"
"$('jaddr').focus()}"
/* file export/import: no network -- carry the whole index as one .aisb file */
"function fileExport(){var a=document.createElement('a');a.href='/api/export-bundle';a.download='ais-export.aisb';document.body.appendChild(a);a.click();a.remove()}"
"async function fileImport(f){var b=await f.arrayBuffer();var r=await fetch('/api/import-bundle',{method:'POST',body:b});"
"if((await r.text()).trim()=='merged'){closeSync();setView(view);alert('Imported.')}else{alert('Couldn\\'t read that file. Pick one made with Export.')}}"
/* links import: one POST per file (Pocket's zip holds several part files). The
 * reply "imported N skipped M new K under MARKER" gives the count and the marker
 * key; the page then shows the batch under it. */
"async function linksImport(fs){var n=0,fresh=0,m='',bad=[];for(var k=0;k<fs.length;k++){var f=fs[k];"
"var r=await fetch('/api/import-links',{method:'POST',body:await f.arrayBuffer()});var t=(await r.text()).trim().split(' ');"
"if(r.ok){n+=parseInt(t[1],10)||0;fresh+=parseInt(t[5],10)||0;m=t[7]||m}else{bad.push(f.name+': '+t.join(' '))}}"
"closeSync();if(!n){setView(view);alert(bad.length?bad.join('\\n'):'No links found in the file.');return}"
"if(m)$('q').value=m;setView('recall');"
"alert((fresh?'Imported '+fresh+' link'+(fresh==1?'':'s')+(m?' under \\''+m+'\\'':'')+(n>fresh?' ('+(n-fresh)+' already here)':'')+'.':'Nothing new. These links are already here.')+(bad.length?'\\n'+bad.join('\\n'):''))}"
/* folder auto-sync: remember the path, run a pass on demand + on load + after a save */
/* The saved folder comes from the SERVER (<index>/syncfolder), not localStorage:
 * clearing browser data must not switch off the user's backup, and the app and the
 * CLI must see the setting. syncFolderSaved() answers from a value fetched at load. */
"var syncFld='';"
"function syncFolderSaved(){return syncFld}"
"async function syncFolderLoad(){try{syncFld=(await(await fetch('/api/sync-folder')).text()).trim()}catch(e){syncFld=''}"
"if(syncFld){$('syncfld').value=syncFld;syncFolderRun(true)}}"
"async function syncFolderRun(silent,force){var p=($('syncfld').value||'').trim();"
"if(!p){if(!silent)$('syncfldmsg').textContent='Enter a folder path.';return}"
"if(!silent)$('syncfldmsg').textContent='Syncing...';"
"$('syncfldany').style.display='none';"
"try{var r=await fetch('/api/sync-folder'+(force?'?force=1':''),{method:'POST',body:p});"
"var s=(await r.text()).trim();"
"if(s=='synced'){syncFldSaid='';syncFld=p;$('syncfldmsg').textContent='Synced.';refresh();return}"
/* A background pass reports its failure too: a folder sync that quietly stops
 * working is the failure this whole path exists to prevent. */
"var m={'no such folder':'No such folder. Create it first, or check the drive is plugged in.',"
"'not a folder':'That path is a file, not a folder.',"
"'cannot read that folder':'That folder cannot be read. Check the drive and permissions.',"
"'folder empty':'That folder holds no device copies at all, though we have synced with it before. The drive may not be mounted, or it was emptied or replaced.',"
"'cannot write':'Merged what was there, but could not write into that folder: it may be read-only or full.'};"
"var msg=m[s]||'Sync failed.';$('syncfldmsg').textContent=msg;"
"$('syncfldany').style.display=(s=='folder empty')?'':'none';"
/* The Sync sheet is hidden most of the time, so a message written only there is no
 * report at all. Say it out loud. */
"syncFolderAlert(msg)}"
"catch(e){syncFolderAlert('Sync failed.');$('syncfldmsg').textContent='Sync failed.'}}"
/* Once per problem: the pass runs on load and after every save, and repeating the
 * same sentence each time trains the user to ignore it. */
"var syncFldSaid='',syncFldTimer=null;"
/* This toast is shared with delete/undo, so hand it back: clear the timer or a
 * later Deleted toast vanishes early, restore the button or that delete is
 * offered with no Undo at all. */
"function syncFolderAlert(msg){if(msg==syncFldSaid)return;syncFldSaid=msg;"
"var t=$('toast');t.firstChild.textContent=msg;$('toastundo').hidden=true;t.hidden=false;"
"if(syncFldTimer)clearTimeout(syncFldTimer);"
"syncFldTimer=setTimeout(function(){syncFldTimer=null;t.hidden=true;$('toastundo').hidden=false},6000)}"
/* far===1 is the second call, after the user agreed to an address outside the
 * private networks (the click passes an event, which is not 1) */
"async function syncJoinGo(far){var url=$('jaddr').value.trim(),tok=$('jtok').value.trim();"
"if(!url||!tok){$('joinstatus').textContent='Enter an address and a code.';return}"
/* a tag sync: say what leaves this device, once, before anything connects */
/* the off-network question first, then the tag's own (the same order as the app) */
"var jt=syncTag;if(jt&&far!==1){var loc=(await(await fetch('/api/sync/local?url='+encodeURIComponent(url))).text()).trim();"
"if(loc=='bad url'){$('joinstatus').textContent='That address looks wrong. Use http://host:port.';return}"
"if(loc=='far'){if(!confirm(farText(url,jt)))return;far=1}"
"var jc=await tagCount(jt);if(!jc){$('joinstatus').textContent='One tag of at most 255 bytes: no space, comma or |, no leading -, and not a due: tag.';return}"
"if(!confirm(tagJoinText(jt,jc,url)))return}"
"$('joinstatus').textContent='Syncing...';"
"var jq=[];if(jt)jq.push('tag='+encodeURIComponent(jt));if(far===1)jq.push('far=1');"
"delFlush();await gdBusy;"   /* a pending Undo settles before anything is sent */
"var r=await fetch('/api/sync/join'+(jq.length?'?'+jq.join('&'):''),{method:'POST',body:url+'\\n'+tok});var s=(await r.text()).trim();"
"if(s=='not local'){$('joinstatus').textContent='';"
"if(confirm(farText(url,jt)))return syncJoinGo(1);return}"
"if(jt&&s.indexOf('merged')==0){$('joinstatus').textContent=tagDone(jt,s.split(' '));refresh()}"
"else if(jt&&s!='half'&&s!='bad url'){$('joinstatus').textContent='Couldn\\'t connect. Check the address, the code and the tag: all three are shown on the other device.'}"
"else if(s=='merged'){$('joinstatus').textContent='Synced. Both devices now have the same items.';refresh()}"
"else if(s=='half'){$('joinstatus').textContent='Half done. Nothing was lost. Sync again to finish.';refresh()}"
"else if(s=='bad url')$('joinstatus').textContent='That address looks wrong. Use http://host:port.';"
"else $('joinstatus').textContent='Couldn\\'t connect. Check both devices are on the same Wi-Fi and the code is still showing.'}"
"$('syncbtn').onclick=openSync;$('synccancel').onclick=closeSync;"
"$('synchostbtn').onclick=syncHost;$('syncjoinbtn').onclick=syncJoinPane;$('jgo').onclick=syncJoinGo;"
"$('getbtn').onclick=openGet;$('synctagbtn').onclick=function(){openTagSync('')};$('staghost').onclick=function(){tagGo(true)};$('stagjoin').onclick=function(){tagGo(false)};"
"$('expbtn').onclick=fileExport;$('impbtn').onclick=function(){$('fileimp').click()};"
"$('fileimp').onchange=function(){if(this.files[0])fileImport(this.files[0]);this.value=''};"
"$('linksbtn').onclick=pickLinks;"
"$('filelinks').onchange=function(){if(this.files.length)linksImport(this.files);this.value=''};"
"$('syncfldbtn').onclick=function(){syncFolderRun(false,0)};"
"$('syncfldany').onclick=function(){syncFolderRun(false,1)};"
"syncFolderLoad();"
"backdrop('syncsheet',closeSync);"
"</script>";

static void write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = SOCK_WRITE(fd, p, n);
        if (w <= 0)
            return;
        p += w;
        n -= (size_t)w;
    }
}

/* The shared folder this index syncs with, kept in <index>/syncfolder -- the same
 * file the app reads and writes, so page, app and CLI agree. Per-device by nature (a
 * mount point on THIS machine), so doc/SYNC.md lists it among the files not to sync. */
static void serve_save_syncfolder(const ais *a, const char *path)
{
    char p[AIS_PATH_MAX];
    FILE *f;

    if (snprintf(p, sizeof p, "%s/syncfolder", a->dir) >= (int)sizeof p)
        return;
    f = fopen(p, "w");
    if (f == NULL)
        return;                       /* best-effort: the sync itself has worked */
    fprintf(f, "%s\n", path);
    fclose(f);
}

/* "" when none is set. */
static void serve_load_syncfolder(const ais *a, char *out, size_t osz)
{
    char p[AIS_PATH_MAX];
    FILE *f;
    size_t n;

    out[0] = '\0';
    if (snprintf(p, sizeof p, "%s/syncfolder", a->dir) >= (int)sizeof p)
        return;
    f = fopen(p, "r");
    if (f == NULL)
        return;
    if (fgets(out, (int)osz, f) == NULL)
        out[0] = '\0';
    fclose(f);
    n = strlen(out);
    while (n > 0 && (out[n-1] == '\n' || out[n-1] == '\r' ||
                     out[n-1] == ' '  || out[n-1] == '\t'))
        out[--n] = '\0';
}

/* Make DIR the index every later run opens. Resolution (locate.h) reads the
 * current named index before the legacy `index =` line, so once --switch has
 * been used that line is ignored: a registered path is made current by name,
 * home clears both, and any other path is written as the legacy default with
 * `current` cleared. */
struct persist_ctx { const char *dir; char name[AIS_KEY_MAX]; };
static int persist_match(const char *name, const char *path, void *vp)
{
    struct persist_ctx *c = vp;
    if (strcmp(path, c->dir) != 0)
        return 0;
    snprintf(c->name, sizeof c->name, "%s", name);
    return 1;
}
static void store_persist(const char *dir)
{
    struct persist_ctx c;
    char home[AIS_PATH_MAX];

    c.dir = dir;
    c.name[0] = '\0';
    if (ais_index_path("home", home, sizeof home) == 1 && strcmp(home, dir) == 0) {
        ais_current_set(NULL);
        ais_default_set(NULL);
        return;
    }
    if (ais_index_list(persist_match, &c) == 1 && c.name[0] != '\0') {
        ais_current_set(c.name);
        return;
    }
    ais_current_set(NULL);
    ais_default_set(dir);
}

/* Is DIR a path /api/store may hand to ais_open? The body of that POST is a
 * network request, not a typed path: ais_open CREATES what it is given, and
 * ais_default_set then persists it into ~/.ais/config as the default index for
 * every later run from every directory. A fuzzer's garbage body was stored that
 * way, so the body is checked here first. Returns NULL when the path is usable,
 * else the one-line reason the client is told. */
static int store_absolute(const char *p)
{
    if (p[0] == '/')
        return 1;
#ifdef _WIN32
    /* A drive path is absolute too, and the native GUI types one. */
    if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) &&
        p[1] == ':' && (p[2] == '/' || p[2] == '\\'))
        return 1;
#endif
    return 0;
}

static const char *store_path_bad(const char *dir)
{
    char parent[AIS_PATH_MAX];
    const unsigned char *u = (const unsigned char *)dir;
    struct stat st;
    size_t n, cut = 0;

    if (!store_absolute(dir))
        return "the index path must be absolute";
    for (; *u != '\0'; u++)
        if (*u < 0x20 || *u == 0x7F)
            return "the index path holds a control byte";
    n = strlen(dir);
    if (n >= AIS_PATH_MAX)
        return "the index path is too long";
    if (stat(dir, &st) == 0)
        return S_ISDIR(st.st_mode) ? NULL : "that path is not a directory";
    /* Absent is allowed: naming a new directory is how the GUI starts a new
     * index. Its PARENT has to exist, so a mistyped body makes no tree. */
    for (n = 0; dir[n] != '\0'; n++)
        if (dir[n] == '/')
            cut = n;
    if (cut == 0)
        cut = 1;                                  /* "/name": the parent is "/" */
    memcpy(parent, dir, cut);
    parent[cut] = '\0';
    if (stat(parent, &st) != 0 || !S_ISDIR(st.st_mode))
        return "no such directory to create the index in";
    return NULL;
}

/* Every 200 carries the browser hardening headers: nosniff (a text/plain API
 * reply must never be sniffed into HTML), DENY (no framing, so no clickjack of
 * the localhost GUI), and a CSP sized to what the two pages need -- the embedded
 * PAGE runs inline script/style only, the $AIS_WEB page adds same-origin
 * stylesheet, icon, manifest and service worker; both fetch() same-origin. */
static void send_head(int fd, const char *ctype)
{
    char h[512];
    int n;

    if (strcmp(ctype, "text/html") == 0)
        ctype = "text/html; charset=utf-8";
    n = snprintf(h, sizeof(h),
                 "HTTP/1.0 200 OK\r\nContent-Type: %s\r\n"
                 "X-Content-Type-Options: nosniff\r\n"
                 "X-Frame-Options: DENY\r\n"
                 "Content-Security-Policy: default-src 'none'; "
                 "script-src 'self' 'unsafe-inline'; "
                 "style-src 'self' 'unsafe-inline'; "
                 "connect-src 'self'; img-src 'self'; manifest-src 'self'\r\n"
                 "Connection: close\r\n\r\n",
                 ctype);
    if (n > 0 && (size_t)n < sizeof(h))
        write_all(fd, h, (size_t)n);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* in-place URL-decode (%xx and '+'). */
static void url_decode(char *s)
{
    char *o = s;
    while (*s != '\0') {
        int hi, lo;
        if (*s == '+') {
            *o++ = ' '; s++;
        } else if (*s == '%' && (hi = hexval((unsigned char)s[1])) >= 0
                             && (lo = hexval((unsigned char)s[2])) >= 0) {
            *o++ = (char)(hi * 16 + lo); s += 3;
        } else {
            *o++ = *s++;
        }
    }
    *o = '\0';
}

/* Copy the value of header NAME (case-insensitive) out of the NUL-terminated header
 * block HDRS into OUT (front-trimmed, truncated to fit). Returns 1 if the header is
 * present. Used for the CSRF origin check. */
static int http_header(const char *hdrs, const char *name, char *out, size_t outsz)
{
    size_t nlen = strlen(name);
    const char *p = hdrs;

    if (outsz == 0)
        return 0;
    out[0] = '\0';
    while (*p != '\0') {
        if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            size_t i = 0;
            while (*v == ' ' || *v == '\t')
                v++;
            while (v[i] != '\0' && v[i] != '\r' && v[i] != '\n' && i + 1 < outsz) {
                out[i] = v[i];
                i++;
            }
            out[i] = '\0';
            return 1;
        }
        p = strchr(p, '\n');            /* next header line */
        if (p == NULL)
            break;
        p++;
    }
    return 0;
}

/* ---- get: stream each matching record's values to the socket ------------ */
struct sink { ais *a; int fd; int meta; struct pagekeys *pk; };

/* The keys of one page of rows, read in ONE pass over the tags
 * (ais_keys_of_ids) before the rows are written. keys_of below asks per row
 * and walks every tag's list each time: 1 s for 100 rows on 3,000 records
 * under 400 tags. A page over PAGEKEYS_MAX rows, or a row this pass did not
 * see, is answered by keys_of as before. */
#define PAGEKEYS_MAX 512
struct pagekeys {
    long id[PAGEKEYS_MAX];
    char *keys[PAGEKEYS_MAX];      /* heap, NULL = no keys */
    size_t len[PAGEKEYS_MAX];
    int n, over, oom;
};

static int pagekeys_find(const struct pagekeys *pk, long id)
{
    int lo = 0, hi = pk->n - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (pk->id[mid] == id)
            return mid;
        if (pk->id[mid] < id)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static int pagekeys_id(long id, void *vp)      /* ais_get_page: ids ascend */
{
    struct pagekeys *pk = vp;
    if (pk->n > 0 && pk->id[pk->n - 1] >= id)
        return 0;
    if (pk->n == PAGEKEYS_MAX) { pk->over = 1; return 1; }
    pk->id[pk->n] = id; pk->keys[pk->n] = NULL; pk->len[pk->n] = 0;
    pk->n++;
    return 0;
}

static int pagekeys_hit(long id, const char *key, void *vp)
{
    struct pagekeys *pk = vp;
    int i = pagekeys_find(pk, id);
    size_t kl = strlen(key);
    char *q;

    if (i < 0)
        return 0;
    if (pk->len[i] + kl + 2 > AIS_LINE_MAX)    /* keys_of drops the tail too */
        return 0;
    q = realloc(pk->keys[i], pk->len[i] + kl + 2);
    if (q == NULL) { pk->oom = 1; return 1; }
    if (pk->len[i] > 0)
        q[pk->len[i]++] = ' ';
    memcpy(q + pk->len[i], key, kl + 1);
    pk->len[i] += kl;
    pk->keys[i] = q;
    return 0;
}

static void pagekeys_free(struct pagekeys *pk)
{
    int i;
    if (pk == NULL)
        return;
    for (i = 0; i < pk->n; i++)
        free(pk->keys[i]);
    free(pk);
}

/* keys-of-id: which visible tags is record ID filed under? Mirrors the embed
 * layer's keysOf -- walk the tags, and for each ask ais_get whether ID is a
 * member. One pass over every tag's list per call: for one record (the edit
 * sheet), and for the rows the page pass above did not cover. Space-separated into BUF ("" if none; a full buffer drops
 * the tail rather than overflowing). */
struct keyhit { long want; int found; };
static int keyhit_cb(long id, void *vp)
{
    struct keyhit *k = vp;
    if (id == k->want) { k->found = 1; return 1; }   /* found: stop the scan */
    return 0;
}
struct keysof { ais *a; long want; char *buf; size_t sz; size_t len; };
static int keysof_tag(const char *key, long count, void *vp)
{
    struct keysof *c = vp;
    char kbuf[AIS_LINE_MAX];
    char *kv[1];
    struct keyhit m;
    (void)count;
    if (strlen(key) >= sizeof kbuf)
        return 0;                              /* skip an absurdly long key */
    strcpy(kbuf, key);                         /* ais_get tokenizes in place */
    kv[0] = kbuf;
    m.want = c->want; m.found = 0;
    ais_get(c->a, kv, 1, AIS_AND, keyhit_cb, &m);
    if (m.found) {
        int n = snprintf(c->buf + c->len, c->sz - c->len, "%s%s",
                         c->len ? " " : "", key);
        if (n > 0 && (size_t)n < c->sz - c->len)
            c->len += (size_t)n;
        else
            c->buf[c->len] = '\0';             /* would not fit: keep what did */
    }
    return 0;
}
static void keys_of(ais *a, long id, char *buf, size_t sz)
{
    struct keysof c;
    c.a = a; c.want = id; c.buf = buf; c.sz = sz; c.len = 0;
    buf[0] = '\0';
    ais_tags(a, keysof_tag, &c);
}

/* The largest document the web editor takes: the whole edit must ride back in
 * one /api/setvalue body, whose request buffer is AIS_LINE_MAX. Bigger bodies
 * stay view-only here (the CLI edits any size). */
#define SERVE_DOC_EDIT_MAX (AIS_LINE_MAX / 2)

/* A multi-line value is stored as a plain-text document blob (blobs/<ts>.txt) whose
 * PATH is the record value; the GUI must show the CONTENT. If VALUE is such a blob,
 * read it (capped) and return "aisdoc:<base64 of "path\ncontent">" in OUT: base64
 * carries the bytes with no newline or '|', so the line-based wire and the client's
 * record split stay intact, and the leading path line lets the client name THIS
 * document to /api/doc and /api/setvalue -- a by-id lookup could pick another value
 * of the same record. Otherwise return VALUE. Single-threaded, so a static read
 * buffer is safe. */
static const char *show_value(ais *a, const char *value, char *out, size_t outsz)
{
    static char doc[AIS_PATH_MAX + AIS_LINE_MAX / 2]; /* "path\n" + preview cap */
    size_t off;
    long got;

    if (strncmp(value, "blobs/", 6) != 0)
        return value;                             /* inline text / URL / secret: as-is */
    off = strlen(value);
    if (off + 1 >= AIS_PATH_MAX)
        return value;
    memcpy(doc, value, off);
    doc[off++] = '\n';
    got = ais_doc_display(a, value, doc + off, sizeof doc - off);
    if (got < 0)
        return value;                             /* absent here: the raw path, viewer badges it */
    if (outsz < 7 + AIS_B64_ENCLEN(off + (size_t)got))
        return value;                             /* won't fit: fall back to the path */
    memcpy(out, "aisdoc:", 7);
    return (b64_encode((const unsigned char *)doc, off + (size_t)got, out + 7, outsz - 7) >= 0)
               ? out : value;
}

static int on_value(long id, const char *value, void *vp)
{
    struct sink *s = vp;
    static char vbuf[AIS_LINE_MAX];
    char id_buf[32];
    const char *v = show_value(s->a, value, vbuf, sizeof vbuf);
    int n = snprintf(id_buf, sizeof id_buf, "%ld|", id);
    if (n <= 0)
        return 0;
    write_all(s->fd, id_buf, (size_t)n);
    if (s->meta) {                 /* id|keys|value: the recall view shows tags */
        static char kbuf[AIS_LINE_MAX];
        int at = s->pk != NULL ? pagekeys_find(s->pk, id) : -1;
        if (at >= 0) {
            if (s->pk->keys[at] != NULL)
                write_all(s->fd, s->pk->keys[at], s->pk->len[at]);
        } else {
            keys_of(s->a, id, kbuf, sizeof kbuf);
            write_all(s->fd, kbuf, strlen(kbuf));
        }
        write_all(s->fd, "|", 1);
    }
    write_all(s->fd, v, strlen(v));
    write_all(s->fd, "\n", 1);
    return 0;
}

static int on_id(long id, void *vp)
{
    struct sink *s = vp;
    ais_record(s->a, id, on_value, s);
    return 0;
}

/* Get records under the keys: AND (intersection) by default, OR (union) when
 * want_or is set (the "Match any tag" box). No automatic relaxation. JOIN: a key
 * stands for its synonyms too. */
static void do_get(ais *a, char *keys, int want_or, int join, long after, int count,
                   int meta, int fd)
{
    int (*page)(ais *, char *const *, int, ais_mode, long, int, ais_id_cb, void *) =
        join ? ais_search : ais_get_page;
    char *kv[AIS_KEYS_MAX];
    int nkeys = 0;
    char *tok, *save;
    struct sink s;

    for (tok = strtok_r(keys, " ", &save); tok != NULL && nkeys < AIS_KEYS_MAX;
         tok = strtok_r(NULL, " ", &save))
        kv[nkeys++] = tok;

    s.a = a; s.fd = fd; s.meta = meta; s.pk = NULL;
    if (nkeys == 0)
        return;
    /* meta: the page's ids first, then their keys in one pass, then the rows */
    if (meta) {
        struct pagekeys *pk = malloc(sizeof *pk);
        if (pk != NULL) {
            pk->n = 0; pk->over = 0; pk->oom = 0;
            page(a, kv, nkeys, want_or ? AIS_OR : AIS_AND, after, count,
                 pagekeys_id, pk);
            if (!pk->over && pk->n > 0 &&
                ais_keys_of_ids(a, pk->id, pk->n, pagekeys_hit, pk) == 0 && !pk->oom)
                s.pk = pk;
            else
                pagekeys_free(pk);
        }
    }
    /* Keyset page: emit COUNT matches with id > AFTER (0/0 = the whole set), so
     * the page infinite-scrolls a large result instead of loading it whole. */
    page(a, kv, nkeys, want_or ? AIS_OR : AIS_AND, after, count, on_id, &s);
    pagekeys_free(s.pk);
}

/* ---- put: the WHOLE body is one record ----------------------------------
 * A pasted block is one entry, not one record per line: ais_put_value() keeps a
 * single line as a plain record and routes a multi-line value to a blob. 1 if
 * stored, 0 if empty/failed. */
static long do_put(ais *a, const char *keys, char *body)
{
    return ais_put_value(a, keys, body) >= 0 ? 1 : 0;
}

/* Encrypt save (?enc=1): BODY is "passphrase\nvalue..." -- the passphrase rides the
 * POST body, never the URL, so it stays out of the browser history. Encrypts VALUE
 * under it and puts the "aisc:" marker. 1 if stored, -2 if VALUE is over
 * AIS_SECRET_INLINE_MAX and -3 on an empty passphrase (the two failures the
 * user can act on, so each gets its own answer), 0 on malformed/failure/
 * no-crypto. */
static long do_put_enc(ais *a, const char *keys, char *body)
{
    char marked[AIS_SECRET_INLINE_BUF];
    char *value;
    long mn, rc = 0;

    value = strchr(body, '\n');
    if (value == NULL)
        return 0;                          /* expected "passphrase\nvalue" */
    *value++ = '\0';                        /* body -> passphrase, value -> the rest */
    if (body[0] == '\0')
        return -3;                         /* an empty password locks nothing */
    if (strlen(value) > AIS_SECRET_INLINE_MAX)
        return -2;
    mn = secret_encrypt((const unsigned char *)value, strlen(value),
                        (const unsigned char *)body, strlen(body), marked, sizeof marked);
    if (mn >= 0)
        rc = (ais_put(a, keys, marked) >= 0) ? 1 : 0;
    secret_wipe(marked, sizeof marked);
    return rc;
}

/* A lock refused for its length, on a save and on an edit. The app's sentence
 * (add_validation.dart); the page shows a 413 body verbatim. */
static const char too_long_locked[] = "HTTP/1.0 413 Payload Too Large\r\n"
    "Connection: close\r\n\r\nA locked note holds about 6000 letters, fewer "
    "in other alphabets. Split it, or save it without a password.\n";

/* ---- /api/find?key=: only the lines whose id is filed under KEY ----------- */
/* ais_find's lines and the key's posting both ascend by id, so one merge pass
 * over the captured output does it. A line longer than the buffer continues in
 * the next read, under the same id. */
struct find_key { FILE *fp; int fd; char line[AIS_LINE_MAX]; int have, cont; long id; };

static void find_key_next(struct find_key *k)
{
    size_t n;
    if (fgets(k->line, sizeof k->line, k->fp) == NULL) { k->have = 0; return; }
    k->have = 1;
    if (!k->cont)
        k->id = atol(k->line);
    n = strlen(k->line);
    k->cont = (n > 0 && k->line[n - 1] != '\n');
}

/* One group of synonyms as a line. VP is the socket. */
static int syn_line(const char *group, void *vp)
{
    int fd = *(int *)vp;

    write_all(fd, group, strlen(group));
    write_all(fd, "\n", 1);
    return 0;
}

static int find_key_cb(long id, void *vp)
{
    struct find_key *k = vp;
    while (k->have && k->id < id)
        find_key_next(k);
    while (k->have && k->id == id) {
        write_all(k->fd, k->line, strlen(k->line));
        find_key_next(k);
    }
    return k->have ? 0 : 1;             /* nothing left to match: stop the merge */
}

/* ---- timeline: "id|ts|keys|value", newest save time first ---------------- */
static int tl_sink(long id, const char *ts, const char *keys,
                   const char *value, void *vp)
{
    struct sink *s = vp;
    static char vbuf[AIS_LINE_MAX];
    char line[AIS_LINE_MAX];
    const char *v = show_value(s->a, value, vbuf, sizeof vbuf);   /* document blob -> content */
    int n = snprintf(line, sizeof(line), "%ld|%s|%s|%s\n", id, ts, keys, v);
    if (n < 0)
        return 0;
    if (n >= (int)sizeof(line)) {        /* a blob-expanded value + big keys can exceed the
                                          * buffer; snprintf returns the untruncated length,
                                          * so writing n bytes would over-read past `line`.
                                          * Clamp, keeping the row newline-framed so the
                                          * client's line parser stays in sync. */
        n = (int)sizeof(line) - 1;
        line[n - 1] = '\n';
    }
    write_all(s->fd, line, (size_t)n);
    return 0;
}

/* ---- tags: "count|key", busiest first ----------------------------------- */
static int tag_sink(const char *key, long count, void *vp)
{
    struct sink *s = vp;
    char line[AIS_KEY_MAX + 32];
    int n = snprintf(line, sizeof(line), "%ld|%s\n", count, key);
    if (n > 0)
        write_all(s->fd, line, (size_t)n);
    return 0;
}

/* the hardening headers ride on a 404 too: an unsniffable, unframable reply
 * on every route, not only the ones that exist */
static void not_found(int fd)
{
    static const char nf[] =
        "HTTP/1.0 404 Not Found\r\nContent-Type: text/plain\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: DENY\r\n"
        "Content-Security-Policy: default-src 'none'\r\n"
        "Connection: close\r\n\r\nnot found\n";
    write_all(fd, nf, sizeof(nf) - 1);
}

static const char *ctype_of(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot != NULL) {
        if (strcmp(dot, ".html") == 0) return "text/html";
        if (strcmp(dot, ".css")  == 0) return "text/css";
        if (strcmp(dot, ".js")   == 0) return "text/javascript";
        if (strcmp(dot, ".svg")  == 0) return "image/svg+xml";
        if (strcmp(dot, ".png")  == 0) return "image/png";
        if (strcmp(dot, ".json") == 0) return "application/json";
        if (strcmp(dot, ".webmanifest") == 0) return "application/manifest+json";
    }
    return "text/plain";
}

/* Serve an external asset <webdir>/<name> if present, so the look can be edited as
 * plain files instead of the embedded PAGE. webdir = $AIS_WEB, else "gui/web". NAME
 * must be one safe filename (letters/digits/._-, no '/' or ".."), so the browser
 * cannot escape the dir. Returns 1 if served. */
static int serve_asset(int fd, const char *name)
{
    /* $AIS_WEB is the documented way to serve the app/ page instead of the embedded
     * one (app/README.md, doc/android-install.md). Traversal is impossible: NAME is
     * one safe filename, checked below. */
    const char *webdir = getenv("AIS_WEB");
    char path[AIS_PATH_MAX], buf[8192];
    FILE *fp;
    size_t n;
    const char *p;

    if (webdir == NULL || webdir[0] == '\0')
        webdir = "gui/web";               /* the dev default */
    if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;                         /* a directory, not an asset */
    /* ASCII by hand, not isalnum(): what counts as alphanumeric above 0x7F is a
     * locale question, and an allowlist guarding a filesystem path must not have
     * a different answer on another machine. */
    for (p = name; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                 (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '-';
        if (!ok)
            return 0;                     /* reject '/', '\\', anything unsafe */
    }
    if (snprintf(path, sizeof(path), "%s/%s", webdir, name) >= (int)sizeof(path))
        return 0;
    fp = fopen(path, "rb");
    if (fp == NULL)
        return 0;
    send_head(fd, ctype_of(name));
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        write_all(fd, buf, n);
    fclose(fp);
    return 1;
}

#ifdef SERVE_HAVE_SYNC
/* ---- LAN sync (Host / Join), mirroring the mobile Sync feature -----------
 * Host: fork an ephemeral child running sync_serve() single-shot, so the
 * single-threaded HTTP loop is not blocked while it waits for a peer; the parent
 * returns the pairing info (URL + token) at once and the page renders a QR of it.
 * The child exits after one peer or the timeout; the parent reaps it. On
 * Windows, which has no fork, the child is a thread (below). Join:
 * synchronous sync_pull() -- a LAN merge is quick. Both use bidir=1, the symmetric
 * exchange the mobile app uses (both devices converge in one round).
 */
#define SERVE_SYNC_BIDIR    1     /* symmetric exchange (matches the mobile Sync) */
#define SERVE_SYNC_TIMEOUT 300    /* seconds the host child waits for one peer:   */
                                  /* unlock, camera, cold start, confirm -- two   */
                                  /* minutes ran out before the phone joined      */

/* A tag Host (POST /api/sync/host?tag=X): which tag the live or last Host
 * served ("" = the whole index), and what it moved: sent, arrived, tagged. The
 * POSIX child reports the three through a pipe, read by the status route. */
static char sync_tagname[AIS_KEY_MAX];
static long sync_tagstat[3];

#ifdef _WIN32
/* The Host is a thread with a FRESH handle to the same dir. The store's
 * LockFileEx lock is per OS handle, so it serialises that merge against this
 * loop's writes as separate processes would. The engine's file-scope state
 * (locate.c's home override, secret.c's prompt buffers, this file's route
 * buffers, mcp.c's) is reached by one side only: the Host path touches none
 * of it. What the two DID share was the incoming-blob temp name, built from
 * the pid; it now carries the thread id (AIS_WRITER_TAG). The outcome codes
 * are the POSIX child's. */
static HANDLE sync_thread = NULL;               /* live Host thread, or NULL (one at a time) */
static volatile LONG sync_last = -2;            /* last Host outcome: 0 served, 1 half, 2 again, else not */
static struct { char dir[AIS_PATH_MAX]; char token[33]; int port; char tag[AIS_KEY_MAX]; } sync_args;

static unsigned __stdcall sync_host_run(void *unused)
{
    ais fresh;
    int rc;
    (void)unused;
    if (ais_open(&fresh, sync_args.dir) != 0)
        return 1;
    ais_on_discard(&fresh, ais_doc_discard_cb, fresh.dir);
    if (sync_args.tag[0] != '\0') {            /* a tag sync: the counts go to sync_tagstat */
        sync_tag_stats st;
        rc = sync_serve_tag(&fresh, sync_args.port, sync_args.token, sync_args.tag,
                            SERVE_SYNC_TIMEOUT, &st);
        sync_tagstat[0] = st.sent; sync_tagstat[1] = st.arrived; sync_tagstat[2] = st.tagged;
    } else
    rc = sync_serve(&fresh, sync_args.port, sync_args.token, SERVE_SYNC_TIMEOUT, SERVE_SYNC_BIDIR);
    ais_close(&fresh);
    return rc == 0 ? 0 : rc == AIS_SYNC_PARTIAL ? 2 : rc == AIS_SYNC_AGAIN ? 3 : 1;
}

/* Collect a finished Host thread and remember its outcome; harmless when none
 * has finished. Called from the routes. */
static void sync_reap(void)
{
    DWORD code;
    if (sync_thread == NULL || WaitForSingleObject(sync_thread, 0) != WAIT_OBJECT_0)
        return;
    if (!GetExitCodeThread(sync_thread, &code))
        code = 1;
    sync_last = code == 0 ? 0 : code == 2 ? 1 : code == 3 ? 2 : -2;
    CloseHandle(sync_thread);
    sync_thread = NULL;
    aisc_wipe(sync_args.token, sizeof sync_args.token);
}
#define SYNC_HOST_BUSY (sync_thread != NULL)
#else
static volatile sig_atomic_t sync_child = -1;   /* live Host child pid, or -1 (one at a time) */
static volatile sig_atomic_t sync_last  = -2;   /* last Host outcome: 0 served, 1 half, 2 again, else not */
static int sync_statfd = -1;                    /* read end of a tag Host child's counts pipe */

/* Reap the Host child if it has finished so it leaves no zombie, remembering its
 * outcome (the child exits 0 when a peer synced, non-zero on timeout/error). Called
 * from a SIGCHLD handler and from the routes; WNOHANG and the pid guard make a
 * double call harmless. Only waitpid and plain assignment here, so it is
 * async-signal-safe. */
static void sync_reap(void)
{
    pid_t pid = (pid_t)sync_child;
    int st;
    if (pid <= 0)
        return;
    if (waitpid(pid, &st, WNOHANG) == pid) {
        sync_last = !WIFEXITED(st) ? -2
                  : (WEXITSTATUS(st) == 0) ? 0
                  : (WEXITSTATUS(st) == 2) ? 1        /* half: see sync_status */
                  : (WEXITSTATUS(st) == 3) ? 2        /* run it again */
                  : -2;
        sync_child = -1;
    }
}

static void sync_on_sigchld(int sig)
{
    (void)sig;
    sync_reap();                               /* async-signal-safe: only waitpid */
}
#define SYNC_HOST_BUSY (sync_child > 0)
#endif /* _WIN32 */

/* The primary LAN IPv4, via connecting a UDP socket (no packet is sent). Same
 * trick as the engine's CLI wrapper; kept local so this stays a pure GUI caller. */
static int sync_lan_ip(char *buf, size_t n)
{
    int fd;
    struct sockaddr_in to, me;
    socklen_t ml = sizeof me;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &to.sin_addr);
    if (connect(fd, (struct sockaddr *)&to, sizeof to) != 0) { SOCK_CLOSE(fd); return -1; }
    if (getsockname(fd, (struct sockaddr *)&me, &ml) != 0) { SOCK_CLOSE(fd); return -1; }
    SOCK_CLOSE(fd);
    return (inet_ntop(AF_INET, &me.sin_addr, buf, n) == NULL) ? -1 : 0;
}

/* Host: generate a token, find this device's LAN IP, fork a child that serves one
 * peer, and reply "http://ip:port\ntoken\n" so the page shows it and draws a QR.
 * The child exits after one peer or the timeout; /api/sync/status reaps it. */
static void sync_host(ais *a, int fd, const char *tag)
{
    char ip[64], token[33], reply[160];
    int port = AIS_SYNC_PORT, m, started;
#ifndef _WIN32
    int statpipe[2] = { -1, -1 };
#endif

    if (tag != NULL && !ais_scope_key_ok(tag)) {
        static const char e[] = "HTTP/1.0 400 Bad Request\r\nConnection: close\r\n\r\n"
            "bad tag\n";
        write_all(fd, e, sizeof(e) - 1);
        return;
    }

    sync_reap();                              /* clear a finished previous Host */
    if (SYNC_HOST_BUSY) {                      /* one at a time */
        static const char e[] = "HTTP/1.0 409 Conflict\r\nConnection: close\r\n\r\n"
            "a sync host is already waiting\n";
        write_all(fd, e, sizeof(e) - 1);
        return;
    }
    if (aisc_token(token, sizeof token) != AISC_OK ||
        sync_lan_ip(ip, sizeof ip) != 0) {
        static const char e[] = "HTTP/1.0 500 Internal Server Error\r\n"
            "Connection: close\r\n\r\ncould not start host\n";
        write_all(fd, e, sizeof(e) - 1);
        return;
    }
#ifdef _WIN32
    {
        uintptr_t th;
        snprintf(sync_args.dir, sizeof sync_args.dir, "%s", a->dir);
        memcpy(sync_args.token, token, sizeof sync_args.token);
        sync_args.port = port;
        snprintf(sync_args.tag, sizeof sync_args.tag, "%s", tag ? tag : "");
        th = _beginthreadex(NULL, 0, sync_host_run, NULL, 0, NULL);
        started = th != 0;
        if (started)
            sync_thread = (HANDLE)th;
    }
#else
    {
    pid_t pid;
    if (tag != NULL && pipe(statpipe) != 0)
        statpipe[0] = statpipe[1] = -1;        /* no counts then; the sync still runs */
    pid = fork();
    if (pid == 0) {                            /* child: serve one peer, then exit */
        ais fresh;
        int rc;
        if (statpipe[0] >= 0) close(statpipe[0]);
        signal(SIGCHLD, SIG_DFL);              /* drop the parent's reaper: its handler */
        SOCK_CLOSE(fd);                        /* would EINTR sync_serve's poll(). Also  */
                                               /* close the client fd we no longer use. */
        /* Fresh handle to the same dir, not the inherited one: separate OFDs, so the
         * store's file lock serializes this merge against the parent's writes. */
        if (ais_open(&fresh, a->dir) != 0)
            _exit(1);
        ais_on_discard(&fresh, ais_doc_discard_cb, fresh.dir);
        if (tag != NULL) {
            sync_tag_stats st;
            long out[3];
            rc = sync_serve_tag(&fresh, port, token, tag, SERVE_SYNC_TIMEOUT, &st);
            out[0] = st.sent; out[1] = st.arrived; out[2] = st.tagged;
            if (statpipe[1] >= 0 && write(statpipe[1], out, sizeof out) != (ssize_t)sizeof out) {
                /* the counts are lost; the outcome in the exit status stands */
            }
        } else
        rc = sync_serve(&fresh, port, token, SERVE_SYNC_TIMEOUT, SERVE_SYNC_BIDIR);
        ais_close(&fresh);
        /* The parent has only an exit status to read: 0 = converged, 2 = half (the
         * peer got ours, we did not get theirs), 3 = both merged but one more round
         * is needed, 1 = timeout/error. */
        _exit(rc == 0 ? 0
              : rc == AIS_SYNC_PARTIAL ? 2
              : rc == AIS_SYNC_AGAIN   ? 3 : 1);
    }
    started = pid > 0;
    if (statpipe[1] >= 0) close(statpipe[1]);
    if (started) {
        /* only now: a Host that failed to start leaves the last one's outcome,
         * tag and counts describing each other */
        if (sync_statfd >= 0) close(sync_statfd);
        sync_child = pid;
        sync_statfd = statpipe[0];
    } else if (statpipe[0] >= 0) {
        close(statpipe[0]);
    }
    }
#endif
    if (!started) {
        static const char e[] = "HTTP/1.0 500 Internal Server Error\r\n"
            "Connection: close\r\n\r\ncould not start host\n";
        write_all(fd, e, sizeof(e) - 1);
        return;
    }
    sync_last = -1;                            /* -1 = still waiting */
    sync_tagstat[0] = sync_tagstat[1] = sync_tagstat[2] = 0;
    snprintf(sync_tagname, sizeof sync_tagname, "%s", tag ? tag : "");
    m = snprintf(reply, sizeof reply, "http://%s:%d\n%s\n", ip, port, token);
    send_head(fd, "text/plain");
    if (m > 0)
        write_all(fd, reply, (size_t)m);
}

/* Status: reap a finished Host and report "waiting" / "synced" / "half" / "again" /
 * "timeout" so the page can poll and tell the user when a peer completed. */
static void sync_status(int fd)
{
    const char *s;
    char tagged[96];
    sync_reap();
#ifndef _WIN32
    if (!SYNC_HOST_BUSY && sync_statfd >= 0) {  /* a finished tag Host: its counts */
        long in[3];
        if (read(sync_statfd, in, sizeof in) == (ssize_t)sizeof in) {
            sync_tagstat[0] = in[0]; sync_tagstat[1] = in[1]; sync_tagstat[2] = in[2];
        }
        close(sync_statfd);
        sync_statfd = -1;
    }
#endif
    if (SYNC_HOST_BUSY)      s = "waiting\n";
    else if (sync_last == 0 && sync_tagname[0] != '\0') {
        /* a tag sync says what moved: sent, arrived, already here and tagged */
        snprintf(tagged, sizeof tagged, "synced %ld %ld %ld\n",
                 sync_tagstat[0], sync_tagstat[1], sync_tagstat[2]);
        s = tagged;
    }
    else if (sync_last == 0) s = "synced\n";
    else if (sync_last == 1) s = "half\n";    /* they got ours, we did not get theirs */
    else if (sync_last == 2) s = "again\n";   /* both merged; one more round needed */
    else                     s = "timeout\n";
    send_head(fd, "text/plain");
    write_all(fd, s, strlen(s));
}

/* Join: pull + merge from a peer's URL with its token (bidir, so the host also
 * converges). Reply "merged" / "half" / "bad url" / "could not connect or wrong
 * token", or "not local" with nothing sent when the host is outside the private
 * networks and BEYOND is not set. With TAG it is a tag sync
 * (sync.h): the reply on success is "merged <sent> <arrived> <tagged>", and a
 * TAG no tag sync takes is a 400 "bad tag". */
static void sync_join(ais *a, char *body, int fd, int beyond, const char *tag)
{
    char host[128], *tok;
    int port, rc;
    size_t bl;
    sync_tag_stats st = { 0, 0, 0 };

    if (tag != NULL && !ais_scope_key_ok(tag)) {
        static const char e[] = "HTTP/1.0 400 Bad Request\r\nConnection: close\r\n\r\n"
            "bad tag\n";
        write_all(fd, e, sizeof(e) - 1);
        return;
    }

    tok = strchr(body, '\n');                  /* body = "url\ntoken" */
    if (tok == NULL) {
        send_head(fd, "text/plain");
        write_all(fd, "bad url\n", 8);
        return;
    }
    *tok++ = '\0';
    bl = strlen(tok);                          /* trim any trailing CR/LF/space */
    while (bl > 0 && (tok[bl-1] == '\r' || tok[bl-1] == '\n' ||
                      tok[bl-1] == ' '  || tok[bl-1] == '\t'))
        tok[--bl] = '\0';
    if (sync_parse_url(body, host, sizeof host, &port) != 0) {
        send_head(fd, "text/plain");
        write_all(fd, "bad url\n", 8);
        return;
    }
    /* A join sends the whole index to the host named. One outside the private
     * networks is refused until the page has asked and resends with ?far=1. */
    if (!beyond && sync_url_is_local(body) == 0) {
        send_head(fd, "text/plain");
        write_all(fd, "not local\n", 10);
        return;
    }
    rc = (tag != NULL) ? sync_pull_tag(a, host, port, tok, tag, 10, &st)
                       : sync_pull(a, host, port, tok, 10, SERVE_SYNC_BIDIR);   /* 10s LAN timeout */
    send_head(fd, "text/plain");
    /* "half" is a SUCCESS with an unfinished second leg: their records are here. */
    if (rc == 0 && tag != NULL) {       /* a tag sync says what moved */
        char line[96];
        int n = snprintf(line, sizeof line, "merged %ld %ld %ld\n", st.sent, st.arrived, st.tagged);
        write_all(fd, line, (size_t)n);
    }
    else if (rc == 0)                   write_all(fd, "merged\n", 7);
    else if (rc == AIS_SYNC_PARTIAL)    write_all(fd, "half\n", 5);
    else                                write_all(fd, "could not connect or wrong token\n", 33);
}
#endif /* SERVE_HAVE_SYNC */

/* ---- one request -------------------------------------------------------- */
/* Discard a payload this index made (encrypted or document blob) before its
 * record is tombstoned, so the content does not outlive it. VP is the index
 * dir; a value pointing at one of the user's own files is untouched. */
static int serve_shred_value(long id, const char *value, void *vp)
{
    (void)id;
    ais_doc_discard((const char *)vp, value);
    return 0;
}

/* Count a record's links without reading them: is there a live record at all?
 * VP is a long *. */
static int count_link_cb(long id, const char *value, void *vp)
{
    (void)id; (void)value;
    (*(long *)vp)++;
    return 0;
}

/* Same, per MATCHED RECORD: the bulk-delete pre-pass. VP is the ais handle. */
static int serve_shred_id(long id, void *vp)
{
    ais *a = vp;
    ais_record(a, id, serve_shred_value, (void *)a->dir);
    return 0;
}

/* BUF holds AIS_LINE_MAX bytes; handle() owns it. */
static void handle_req(ais *a, int fd, char *buf)
{
    char nokeys[1] = "";
    ssize_t n;
    char *method, *path, *query, *body, *keys = nokeys, *sp;
    int want_or = 0;                      /* "Match any tag" -> AIS_OR; default AND */
    int enc = 0;                          /* ?enc=1 -> encrypt the value before storing */
#ifdef SERVE_HAVE_SYNC
    int force = 0;                        /* ?force=1 -> accept a remembered folder gone empty */
    char *synctag = NULL;                 /* ?tag=X -> a tag sync (host, join, tag-count) */
    char *syncurl = NULL;                 /* ?url=X -> /api/sync/local */
    int beyond = 0;                       /* ?far=1 -> join a host outside the private networks
                                           * (`far` is a macro in the Windows headers) */
#endif
    int forget = 0;                       /* ?forget=1 -> compaction also drops the
                                           * tombstone hashes (see /api/compact)   */
    long reqid = 0;                       /* ?id= for /api/del and /api/update      */
    long before = 0;                      /* ?before= cursor for /api/timeline paging */
    long after = 0;                       /* ?after= id cursor for /api/get paging    */
    int meta = 0;                         /* ?meta=1: /api/get lines carry keys too   */
    int join = 0;                         /* ?syn=1: /api/get reads synonyms as one   */
    long afterc = 0;                      /* ?afterc= count cursor for /api/tags paging */
    char *afterk = nokeys;                /* ?afterk= key cursor for /api/tags paging */
    char *tprefix = nokeys;               /* ?prefix= for /api/tags: completions only */
    char *docv = nokeys;                  /* ?v= stored blobs/ value for /api/doc     */
    char *findq = nokeys;                 /* ?q= value substring for /api/find        */
    long body_len = 0;                    /* Content-Length, for a big POST body      */
    int  count = 0;                       /* ?count= page size (0 => engine default)  */
    char *tlfrom = nokeys, *tlto = nokeys; /* ?from= ?to= date range (YYYY-MM-DD)      */
    char *tlkey = nokeys;                 /* ?key= one tag: /api/timeline, /api/find under it */
    int  cross_site = 0;                  /* CSRF: request from another web origin    */
    int  bad_host = 0;                    /* DNS rebinding: Host is not this server   */

    n = SOCK_READ(fd, buf, (size_t)AIS_LINE_MAX - 1);   /* first read: usually the whole request */
    if (n <= 0)
        return;
    buf[n] = '\0';

    /* The header block itself can arrive split across TCP segments. Read until the
     * blank line that ends the headers is in hand, so Content-Length is parsed from
     * the COMPLETE header block and a header-fragmented request is not misparsed as
     * an empty POST. Bounded by buf; the per-socket recv timeout (ais_serve) caps
     * the wait. */
    while (strstr(buf, "\r\n\r\n") == NULL && (size_t)n < (size_t)AIS_LINE_MAX - 1) {
        ssize_t k = SOCK_READ(fd, buf + n, (size_t)AIS_LINE_MAX - 1 - (size_t)n);
        if (k <= 0)
            break;
        n += k;
        buf[n] = '\0';
    }

    /* Content-Length up front, from the header block only, before the request
     * line is tokenized in place (which plants NULs that would cut a later
     * strstr short). Needed for a big POST body like /api/import-bundle. */
    {
        char *he = strstr(buf, "\r\n\r\n");
        char keep = '\0';
        char *cl;
        if (he != NULL) { keep = *he; *he = '\0'; }
        cl = strstr(buf, "Content-Length:");
        if (cl == NULL) cl = strstr(buf, "content-length:");
        if (cl != NULL) body_len = atol(cl + 15);

        /* CSRF guard: a browser tags every request with Sec-Fetch-Site. The GUI's
         * own fetches are "same-origin"; a direct address-bar hit is "none". Any
         * other value ("cross-site"/"same-site") is a DIFFERENT web page driving our
         * localhost API with the user's ambient authority, which could push the whole
         * index to an attacker (via /api/sync/join) or inject/delete records. Refuse
         * those on the API. Older clients without the header fall back to an Origin
         * check; non-browser callers (curl, the CLI, the tests) send neither. */
        {
            char hv[64];
            if (http_header(buf, "Sec-Fetch-Site", hv, sizeof hv)) {
                if (strcmp(hv, "same-origin") != 0 && strcmp(hv, "none") != 0)
                    cross_site = 1;
            } else if (http_header(buf, "Origin", hv, sizeof hv)) {
                /* Match the WHOLE host, not a 16-char prefix: a bare strncmp would
                 * accept the attacker-controlled http://localhost.evil.example as
                 * same-origin. The literal must be followed by end-of-string or a
                 * ':' port, nothing else. */
                int local = (strncmp(hv, "http://127.0.0.1", 16) == 0 ||
                             strncmp(hv, "http://localhost", 16) == 0) &&
                            (hv[16] == '\0' || hv[16] == ':');
                if (!local)
                    cross_site = 1;
            }
        }

        /* DNS-rebinding guard: the server binds 127.0.0.1 only, so the sole
         * legitimate Hosts are 127.0.0.1 and localhost (any port). A page at
         * evil.example whose DNS is re-pointed at 127.0.0.1 reaches this socket
         * with Host: evil.example -- refuse it before any route runs. Same
         * whole-name-then-':' match as the Origin check above. A request with
         * no Host header passes: every browser sends one; bare HTTP/1.0
         * scripts do not, and they are not the rebinding vector. */
        {
            char hv[128];
            if (http_header(buf, "Host", hv, sizeof hv)) {
                int local = (strncmp(hv, "127.0.0.1", 9) == 0 ||
                             strncmp(hv, "localhost", 9) == 0) &&
                            (hv[9] == '\0' || hv[9] == ':');
                if (!local)
                    bad_host = 1;
            }
        }
        if (he != NULL) *he = keep;
    }

    if (bad_host) {
        static const char e[] = "HTTP/1.0 403 Forbidden\r\n"
            "Connection: close\r\n\r\nhost not allowed\n";
        write_all(fd, e, sizeof(e) - 1);
        return;
    }

    body = strstr(buf, "\r\n\r\n");       /* split headers from body first... */
    if (body != NULL) { *body = '\0'; body += 4; }
    else              { body = buf + n; }

    /* The reads above can hold only the headers: a browser's fetch() routinely sends
     * the POST body in a later packet. Read until the whole body is in, or we parse
     * an empty value and close the socket with the body still unread, which resets
     * the connection ("failed to fetch") with nothing saved. Bounded by buf. */
    if (body_len > 0) {
        ssize_t have = n - (body - buf);
        while (have < body_len && (size_t)n < (size_t)AIS_LINE_MAX - 1) {
            ssize_t k = SOCK_READ(fd, buf + n, (size_t)AIS_LINE_MAX - 1 - (size_t)n);
            if (k <= 0) break;
            n += k;
            have += k;
        }
        buf[n] = '\0';

        /* The body did not fit the request buffer. Reading only what fits TRUNCATES
         * the value, and leaving the tail unread RSTs the peer on close. Drain the
         * remainder off the socket and refuse with 413. The two large-body routes,
         * /api/import-bundle and /api/import-links, stream their own body (read
         * Content-Length directly), so exempt them: matched on the request line,
         * not anywhere in the buffer, or a value holding that text would be saved
         * truncated. */
        if (have < body_len &&
            strncmp(buf, "POST /api/import-bundle ", 24) != 0 &&
            strncmp(buf, "POST /api/import-links ", 23) != 0) {
            char sink[4096];
            while (have < body_len) {
                ssize_t k = SOCK_READ(fd, sink, sizeof(sink));
                if (k <= 0) break;
                have += k;
            }
            secret_wipe(sink, sizeof sink);
            {
                static const char e[] = "HTTP/1.0 413 Payload Too Large\r\n"
                    "Connection: close\r\n\r\nThis note is too long to save here "
                    "(over 64 KB). Split it into two notes.\n";
                write_all(fd, e, sizeof(e) - 1);
            }
            return;
        }
    }

    method = buf;                         /* ...then parse the request line   */
    path = strchr(buf, ' ');
    if (path == NULL)
        return;
    *path++ = '\0';
    sp = strchr(path, ' ');
    if (sp != NULL) *sp = '\0';
    query = strchr(path, '?');
    if (query != NULL) *query++ = '\0';

    /* CSRF: refuse cross-origin browser calls to the API surface (see the header
     * parse above). The page + assets stay reachable (direct nav is "none"). */
    if (cross_site && strncmp(path, "/api/", 5) == 0) {
        static const char e[] = "HTTP/1.0 403 Forbidden\r\n"
            "Connection: close\r\n\r\ncross-origin request refused\n";
        write_all(fd, e, sizeof(e) - 1);
        return;
    }

    while (query != NULL && *query != '\0') {   /* params: keys=... & optional all=1 */
        char *amp = strchr(query, '&');
        if (amp != NULL) *amp = '\0';
        if (strncmp(query, "keys=", 5) == 0) {
            keys = query + 5;
            url_decode(keys);
        } else if (strncmp(query, "or=", 3) == 0) {
            want_or = (query[3] == '1');
        } else if (strncmp(query, "enc=", 4) == 0) {
            enc = (query[4] == '1');
        } else if (strncmp(query, "forget=", 7) == 0) {
            forget = (query[7] == '1');
#ifdef SERVE_HAVE_SYNC
        } else if (strncmp(query, "force=", 6) == 0) {
            force = (query[6] == '1');       /* sync a remembered folder that is now empty */
        } else if (strncmp(query, "far=", 4) == 0) {
            beyond = (query[4] == '1');      /* join a host outside the private networks */
        } else if (strncmp(query, "tag=", 4) == 0) {
            synctag = query + 4;             /* a tag sync: host, join, tag-count */
            url_decode(synctag);
        } else if (strncmp(query, "url=", 4) == 0) {
            syncurl = query + 4;
            url_decode(syncurl);
#endif
        } else if (strncmp(query, "id=", 3) == 0) {
            reqid = strtol(query + 3, NULL, 10);
        } else if (strncmp(query, "before=", 7) == 0) {
            before = strtol(query + 7, NULL, 10);
        } else if (strncmp(query, "after=", 6) == 0) {
            after = strtol(query + 6, NULL, 10);
        } else if (strncmp(query, "syn=", 4) == 0) {
            join = (query[4] == '1');
        } else if (strncmp(query, "meta=", 5) == 0) {
            meta = (query[5] == '1');
        } else if (strncmp(query, "afterc=", 7) == 0) {
            afterc = strtol(query + 7, NULL, 10);
        } else if (strncmp(query, "afterk=", 7) == 0) {
            afterk = query + 7;
            url_decode(afterk);
        } else if (strncmp(query, "prefix=", 7) == 0) {
            tprefix = query + 7;
            url_decode(tprefix);
        } else if (strncmp(query, "count=", 6) == 0) {
            count = atoi(query + 6);
        } else if (strncmp(query, "from=", 5) == 0) {
            tlfrom = query + 5;
            url_decode(tlfrom);
        } else if (strncmp(query, "to=", 3) == 0) {
            tlto = query + 3;
            url_decode(tlto);
        } else if (strncmp(query, "key=", 4) == 0) {
            tlkey = query + 4;
            url_decode(tlkey);
        } else if (strncmp(query, "v=", 2) == 0) {
            docv = query + 2;                /* /api/doc: a stored "blobs/" value */
            url_decode(docv);
        } else if (strncmp(query, "q=", 2) == 0) {
            findq = query + 2;               /* /api/find: the value substring */
            url_decode(findq);
        }
        query = (amp != NULL) ? amp + 1 : NULL;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/get") == 0) {
        send_head(fd, "text/plain");
        do_get(a, keys, want_or, join, after, count, meta, fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/find") == 0) {
        /* Content search over the values (?q=TEXT): the same "id|value" lines
         * /api/get emits, straight from ais_find (case-insensitive, as
         * --find). Captured via a tmpfile, as /api/stats is, because ais_find
         * writes to a FILE; bounded by the result, not the store. */
        FILE *fp = ais_tmpfile();
        send_head(fd, "text/plain");
        if (fp != NULL) {
            char fb[8192];
            size_t rn;
            if (ais_find(a, findq, fp) >= 0 && fflush(fp) == 0) {
                rewind(fp);
                if (tlkey[0]) {                 /* ?key=: inside the project only */
                    struct find_key k;
                    char *ks[1];
                    k.fp = fp; k.fd = fd; k.have = 0; k.cont = 0; k.id = 0;
                    ks[0] = tlkey;
                    find_key_next(&k);
                    if (k.have)
                        ais_search(a, ks, 1, AIS_AND, 0, 0, find_key_cb, &k);
                } else
                    while ((rn = fread(fb, 1, sizeof fb, fp)) > 0)
                        write_all(fd, fb, rn);
            }
            fclose(fp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/put") == 0) {
        char msg[64];
        long n0 = -1, n1 = -1, c;
        /* A save of text the index already holds lands on the SAME record (a
         * value is identity): restamped to now, keys attached, no new row. The
         * reply must say so -- "saved" reads as a second note, and the missing
         * row as data loss. A merge is the one save that adds no live record. */
        ais_count_live(a, &n0);
        c = enc ? do_put_enc(a, keys, body) : do_put(a, keys, body);
        if (c == -2) {
            write_all(fd, too_long_locked, sizeof(too_long_locked) - 1);
        } else if (c == -3) {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\nEnter a password to lock it.\n";
            write_all(fd, e, sizeof(e) - 1);
        } else if (c <= 0) {
            /* Saving nothing is a FAILURE, not a 200 with a count of zero: on a
             * 200 both pages close the sheet as if the value had been stored, and
             * for an encrypted save on a build with no crypto module that loses
             * the thing the user was trying to protect. */
            static const char e[] = "HTTP/1.0 500 Internal Server Error\r\n"
                "Connection: close\r\n\r\nnothing was saved\n";
            write_all(fd, e, sizeof(e) - 1);
        } else {
            int merged = (n0 >= 0 && ais_count_live(a, &n1) == 0 && n1 == n0);
            int m = merged
                  ? snprintf(msg, sizeof(msg), "merged with an existing record\n")
                  : snprintf(msg, sizeof(msg), "saved %ld record(s)\n", c);
            send_head(fd, "text/plain");
            if (m > 0)
                write_all(fd, msg, (size_t)m);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/reveal") == 0) {
        /* body = "passphrase\nmarked-value"; decrypt and return the cleartext
         * (empty body = could not decrypt). The passphrase rides the body, not
         * the URL, so it stays out of the browser history. */
        char *value = strchr(body, '\n');
        send_head(fd, "text/plain");
        if (value != NULL) {
            unsigned char out[AIS_LINE_MAX];
            long n;
            *value++ = '\0';                  /* body -> passphrase */
            n = secret_decrypt(value, (const unsigned char *)body, strlen(body),
                               out, sizeof out);
            if (n > 0)
                write_all(fd, (char *)out, (size_t)n);
            secret_wipe(out, sizeof out);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/del") == 0) {
        /* delete record ?id=N (the handle from the id|value lines). Deleting a
         * secret must not leave its ciphertext on disk, and exportable,
         * afterwards -- but the delete goes first (see ais_embed_del), so a
         * refused one cannot destroy the payload of a record that stays. */
        long nlive = 0;
        if (reqid > 0 && tomb_contains(a, reqid) == 0)
            ais_record(a, reqid, count_link_cb, &nlive);
        if (reqid > 0 && nlive == 0) {
            /* no live record: nothing to delete, and the page says which id */
            char msg[64];
            int len = snprintf(msg, sizeof msg, "no record %ld\n", reqid);
            static const char h[] = "HTTP/1.0 404 Not Found\r\nContent-Type: text/plain\r\n"
                "Connection: close\r\n\r\n";
            write_all(fd, h, sizeof(h) - 1);
            write_all(fd, msg, (size_t)len);
        } else if (reqid > 0 && ais_del(a, reqid) == 0) {
            send_head(fd, "text/plain");
            write_all(fd, "deleted\n", 8);
        } else {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\ncannot delete\n";
            write_all(fd, e, sizeof(e) - 1);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/update") == 0) {
        /* edit record ?id=N keys=...  (KEY attaches, -KEY detaches) */
        if (reqid > 0 && keys[0] != '\0' && ais_update(a, reqid, keys) == 0) {
            send_head(fd, "text/plain");
            write_all(fd, "updated\n", 8);
        } else {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\nCouldn't update the tags.\n";
            write_all(fd, e, sizeof(e) - 1);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/untag") == 0) {
        /* Remove the tag ?keys=KEY from every record, destroying nothing: the
         * non-destructive half of the pair below, and the page must offer BOTH or a
         * user who only wants the tag gone reaches for the delete. ONE tag, not the
         * whitespace-separated list every other endpoint takes: key_encode would fold
         * "a b" to "a_b" and report a cheerful 200 for a no-op on a tag that cannot
         * exist. */
        int nu = (keys[0] != '\0' && strcspn(keys, " \t") == strlen(keys))
                 ? ais_untag_key(a, keys) : -1;
        if (nu >= 0) {
            char msg[64];
            int len = snprintf(msg, sizeof msg, "untagged %d\n", nu);
            send_head(fd, "text/plain");
            write_all(fd, msg, (size_t)len);
        } else {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\ncannot untag\n";
            write_all(fd, e, sizeof(e) - 1);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/rename-tag") == 0) {
        /* Rename the tag ?keys=OLD to ?to=NEW on every record (ais_rename_key).
         * ONE tag each, as /api/untag takes it. ?to= is the parameter the
         * timeline's date range reads too, so it arrives in tlto. */
        int nr = (keys[0] != '\0' && strcspn(keys, " \t") == strlen(keys) && tlto[0] != '\0')
                 ? ais_rename_key(a, keys, tlto) : -1;
        if (nr >= 0) {
            char msg[64];
            int len = snprintf(msg, sizeof msg, "renamed %d\n", nr);
            send_head(fd, "text/plain");
            write_all(fd, msg, (size_t)len);
        } else {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\ncannot rename\n";
            write_all(fd, e, sizeof(e) - 1);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/synonyms") == 0) {
        send_head(fd, "text/plain");
        ais_synonyms(a, syn_line, &fd);
    } else if (strcmp(method, "POST") == 0 && (strcmp(path, "/api/synonym") == 0 ||
                                               strcmp(path, "/api/del-synonym") == 0)) {
        /* ?keys=TAG&to=OTHER makes two tags synonyms; del- takes TAG out of its
         * group. ONE tag each, as /api/untag takes it. */
        int del = (path[5] == 'd');
        int r = (keys[0] == '\0' || strcspn(keys, " \t") != strlen(keys)) ? -3
              : del ? ais_synonym_del(a, keys) : ais_synonym_add(a, keys, tlto);
        if (r >= 0) {
            send_head(fd, "text/plain");
            write_all(fd, "done\n", 5);
        } else {
            char e[128];
            int len = snprintf(e, sizeof e, "HTTP/1.0 %s\r\nConnection: close\r\n\r\n%s\n",
                               r == -1 ? "500 Internal Server Error" : "400 Bad Request",
                               r == -1 ? "cannot write the synonyms"
                             : r == -2 ? "too many synonyms"
                             : del ? "not one tag" : "not two tags");
            write_all(fd, e, (size_t)len);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/del-ids") == 0) {
        /* Delete the records whose ids the body lists (blanks or newlines
         * between them), each as /api/del does it: ais_del, so a secret's or a
         * document's payload goes with its record. "deleted N" counts the live
         * records that went; an id that names none is passed over. The page's
         * "Delete all these items" sends the ids it showed the count of. */
        long nd = 0;
        char *p = body;
        for (;;) {
            char *end;
            long id, nlive = 0;
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
                p++;
            if (*p == '\0')
                break;
            id = strtol(p, &end, 10);
            if (end == p || (*end != '\0' && *end != ' ' && *end != '\n' &&
                             *end != '\r' && *end != '\t'))
                break;                       /* not a number ("3abc" too): the rest is ignored */
            p = end;
            if (id > 0 && tomb_contains(a, id) == 0)
                ais_record(a, id, count_link_cb, &nlive);
            if (nlive > 0 && ais_del(a, id) == 0)
                nd++;
        }
        {
            char msg[64];
            int len = snprintf(msg, sizeof msg, "deleted %ld\n", nd);
            send_head(fd, "text/plain");
            write_all(fd, msg, (size_t)len);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/del-under") == 0) {
        /* DELETE every record filed under ?keys=KEY. Shred blobs first, as the
         * CLI's --del-under does: ais_del_key never calls the discard callback
         * that ais_del (behind /api/del) uses. */
        if (keys[0] != '\0' && strcspn(keys, " \t") == strlen(keys)) {
            char *k1[1];
            int nd;
            k1[0] = keys;
            ais_get(a, k1, 1, AIS_AND, serve_shred_id, (void *)a);
            nd = ais_del_key(a, keys);
            if (nd >= 0) {
                char msg[64];
                int len = snprintf(msg, sizeof msg, "deleted %d\n", nd);
                send_head(fd, "text/plain");
                write_all(fd, msg, (size_t)len);
            } else {
                static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                    "Connection: close\r\n\r\ncannot delete\n";
                write_all(fd, e, sizeof(e) - 1);
            }
        } else {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\ncannot delete\n";
            write_all(fd, e, sizeof(e) - 1);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/version") == 0) {
        /* A browser cannot run `ais --version`, and which number moved is the first
         * thing a bug report needs. Engine and on-disk format; the page adds its own. */
        char vbuf[128];
        int vn = snprintf(vbuf, sizeof vbuf, "engine: %s\nformat: v%d\n",
                          ais_version(), AIS_FORMAT_VERSION);
        send_head(fd, "text/plain");
        if (vn > 0)
            write_all(fd, vbuf, (size_t)vn);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/stats") == 0) {
        /* The same three lines as `ais --stats`. The GUI needs the deleted count to
         * say what "clean up" would reclaim. */
        FILE *sp = ais_tmpfile();
        send_head(fd, "text/plain");
        if (sp != NULL) {
            char sbuf[512];
            size_t n;
            if (ais_stats(a, sp) == 0 && fflush(sp) == 0) {
                rewind(sp);
                while ((n = fread(sbuf, 1, sizeof sbuf, sp)) > 0)
                    write_all(fd, sbuf, n);
            }
            fclose(sp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/compact") == 0) {
        /* Reclaim deleted records. ?forget=1 also strips the tombstone hashes, so the
         * deletions stay in force here but stop travelling and stop being testable.
         * Reachable from the GUI because a phone has no CLI. */
        if ((forget ? ais_compact_purge(a) : ais_compact(a)) == 0) {
            send_head(fd, "text/plain");
            write_all(fd, forget ? "cleaned and forgotten\n" : "cleaned\n",
                      forget ? 22 : 8);
        } else {
            static const char e[] = "HTTP/1.0 500 Internal Server Error\r\n"
                "Connection: close\r\n\r\ncould not clean up\n";
            write_all(fd, e, sizeof(e) - 1);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/keys") == 0) {
        /* the visible tags of record ?id=N (for the edit dialog's chips) */
        static char kb[AIS_LINE_MAX];
        send_head(fd, "text/plain");
        if (reqid > 0) {
            keys_of(a, reqid, kb, sizeof kb);
            write_all(fd, kb, strlen(kb));
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/doc") == 0) {
        /* the FULL text of the document behind ?v= (a stored "blobs/" value,
         * carried on every aisdoc: row). The list views hold only a bounded
         * preview (show_value), so the editor must start here or a long note's
         * tail would be cut on save. Refused -- and the GUI then offers no text
         * edit -- when the body is not editable text (NUL / non-UTF-8: a
         * browser would substitute replacement characters and a save would
         * write them back) or would not fit the one-request save. */
        char dpath[AIS_PATH_MAX];
        char *dbody = NULL;
        size_t dlen = 0;
        if (ais_doc_is_blob(a, docv, dpath, sizeof dpath))
            dbody = ais_doc_read(a, docv, &dlen);
        if (dbody != NULL && dlen <= SERVE_DOC_EDIT_MAX &&
            ais_doc_text_ok(dbody, dlen)) {
            send_head(fd, "text/plain");
            write_all(fd, dbody, dlen);
        } else {
            static const char e[] = "HTTP/1.0 404 Not Found\r\n"
                "Connection: close\r\n\r\nnot editable here\n";
            write_all(fd, e, sizeof(e) - 1);
        }
        free(dbody);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/setvalue") == 0) {
        /* body = "oldvalue\nnewtext": rewrite record ?id=N's value in place,
         * keeping its id + timeline slot. The old value is one line by
         * construction (a document's is its "blobs/" path, from /api/doc); the
         * new text may span lines, and the engine picks the representation at
         * this write as saving does (ais_set_value_text). With enc=1 a
         * passphrase line comes first and the text is locked under it
         * (ais_set_value_locked). The reply's second line is the value as the
         * list views carry it, so the page repaints the row in place. */
        static char now[AIS_LINE_MAX], vbuf[AIS_LINE_MAX];
        char *pass = enc ? body : NULL;
        char *old = body, *nv;
        if (enc && (old = strchr(body, '\n')) != NULL)
            *old++ = '\0';
        nv = (old != NULL) ? strchr(old, '\n') : NULL;
        if (nv != NULL)
            *nv++ = '\0';
        if (enc && nv != NULL && strlen(nv) > AIS_SECRET_INLINE_MAX) {
            write_all(fd, too_long_locked, sizeof(too_long_locked) - 1);
        } else if (reqid > 0 && nv != NULL) {
            /* -6: a locked note's text is never replaced in the clear */
            int rc = !enc && strncmp(old, "aisc:", 5) == 0 ? -6
                   : enc ? ais_set_value_locked(a, reqid, old, nv, pass, now, sizeof now)
                         : ais_set_value_text(a, reqid, old, nv, now, sizeof now);
            if (rc == 0) {
                const char *v = show_value(a, now, vbuf, sizeof vbuf);
                send_head(fd, "text/plain");
                write_all(fd, "updated\n", 8);
                write_all(fd, v, strlen(v));
                write_all(fd, "\n", 1);
            } else {
                /* The body names the cause, in the app's sentences (main.dart):
                 * the page shows it as is. */
                const char *why =
                    (rc == -2) ? "An item already holds that text: another one,"
                                 " or this one as another link.\n" :
                    (rc == -3) ? "A deleted item still holds that text."
                                 " Run Free up space first.\n" :
                    (rc == -5) ? "Wrong password. Try again.\n" :
                    (rc == -6) ? "This note is locked. Unlock it first.\n" :
                                 "Couldn't update the text.\n";
                char e[256];
                int  n = snprintf(e, sizeof e, "HTTP/1.0 400 Bad Request\r\n"
                                  "Connection: close\r\n\r\n%s", why);
                write_all(fd, e, (size_t)n);
            }
        } else {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\nCouldn't update the text.\n";
            write_all(fd, e, sizeof(e) - 1);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/timeline") == 0) {
        struct sink s;
        s.a = a; s.fd = fd;
        send_head(fd, "text/plain");
        if (tlkey[0])                         /* ?key=: the page under one tag (the project) */
            ais_timeline_key(a, tlkey, before, count, tlfrom, tlto, tl_sink, &s);
        else
            ais_timeline(a, before, count, tlfrom, tlto, tl_sink, &s);  /* one page + date range */
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/due") == 0) {
        /* The reminders: every record under an elapsed due: key, the timeline's
         * row shape, id ascending. The server's local day decides. */
        struct sink s;
        s.a = a; s.fd = fd;
        send_head(fd, "text/plain");
        ais_due(a, NULL, tl_sink, &s);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/tags") == 0) {
        struct sink s;
        s.a = a; s.fd = fd;
        send_head(fd, "text/plain");
        if (tprefix[0]) {
            /* ?prefix=: the busiest completions of a typed prefix, read from its
             * shard alone (the per-keystroke call); count defaults to 6 */
            int want = (count >= 1 && count <= AIS_TAGS_PREFIX_MAX) ? count : 6;
            ais_tags_prefix(a, tprefix, want, tag_sink, &s);
        } else {
            /* keyset page over the busiest-first cloud: afterk "" = the first page */
            ais_tags_page(a, afterc, afterk[0] ? afterk : NULL, count, tag_sink, &s);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/where") == 0) {
        send_head(fd, "text/plain");          /* the current store (index dir) */
        write_all(fd, a->dir, strlen(a->dir));
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/sync-folder") == 0) {
        char sf[AIS_PATH_MAX];                /* "" when none is set */
        serve_load_syncfolder(a, sf, sizeof sf);
        send_head(fd, "text/plain");
        write_all(fd, sf, strlen(sf));
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/store") == 0) {
        /* Switch the active index: the body is the new directory, checked by
         * store_path_bad before anything is opened or persisted. Then reopen it,
         * restoring the old one if it cannot be opened (single-threaded, so the
         * in-place reopen is safe), and record it as the default for next run.
         * localhost only, single user. */
        char olddir[AIS_PATH_MAX];
        char *nd = body;
        size_t bl;
        while (*nd == ' ' || *nd == '\t') nd++;
        bl = strlen(nd);
        while (bl > 0 && (nd[bl-1] == '\r' || nd[bl-1] == '\n' ||
                          nd[bl-1] == ' '  || nd[bl-1] == '\t'))
            nd[--bl] = '\0';
        snprintf(olddir, sizeof(olddir), "%s", a->dir);
        if (nd[0] != '\0' && strcmp(nd, olddir) != 0) {
            const char *why = store_path_bad(nd);
            if (why != NULL) {
                char e[256];
                int  n = snprintf(e, sizeof e, "HTTP/1.0 400 Bad Request\r\n"
                                  "Connection: close\r\n\r\n%s\n", why);
                write_all(fd, e, (size_t)n);
                return;                        /* accept loop closes fd */
            }
            ais_close(a);
            if (ais_open(a, nd) != 0) {
                static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                    "Connection: close\r\n\r\ncannot open that index\n";
                ais_open(a, olddir);          /* restore the previous store */
                ais_on_discard(a, ais_doc_discard_cb, a->dir);   /* a reopen clears it */
                write_all(fd, e, sizeof(e) - 1);
                return;                        /* accept loop closes fd */
            }
            ais_on_discard(a, ais_doc_discard_cb, a->dir);
            store_persist(nd);                /* the default next run */
        }
        send_head(fd, "text/plain");
        write_all(fd, a->dir, strlen(a->dir));
#ifdef SERVE_HAVE_SYNC
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/sync/host") == 0) {
        sync_host(a, fd, synctag);             /* fork a child to serve one peer */
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/sync/status") == 0) {
        sync_status(fd);                       /* poll: waiting / synced / half / again / timeout */
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/sync/join") == 0) {
        sync_join(a, body, fd, beyond, synctag); /* pull + merge from a host's url+token */
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/sync/local") == 0) {
        /* Is ?url= on a private network (sync_url_is_local)? "local", "far" or
         * "bad url". Connects to nothing: the page asks this before a tag join,
         * so the off-network question can come before the tag's own. */
        int loc = (syncurl == NULL) ? -1 : sync_url_is_local(syncurl);
        const char *t = (loc == 1) ? "local\n" : (loc == 0) ? "far\n" : "bad url\n";
        send_head(fd, "text/plain");
        write_all(fd, t, strlen(t));
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/tag-count") == 0) {
        /* "<records> <locked>": what a sync of ?tag= would send from here, and
         * the locked records it would hold back. 400 for a tag no sync takes. */
        long recs = 0, locked = 0;
        if (synctag == NULL || sync_tag_count(a, synctag, &recs, &locked) != 0) {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\nConnection: close\r\n\r\n"
                "bad tag\n";
            write_all(fd, e, sizeof(e) - 1);
        } else {
            char line[64];
            int n = snprintf(line, sizeof line, "%ld %ld\n", recs, locked);
            send_head(fd, "text/plain");
            write_all(fd, line, (size_t)n);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/export-bundle") == 0) {
        /* Download the WHOLE index as one plaintext .aisb bundle (no passphrase):
         * carry it by Drive / USB / email and Import it elsewhere. Same format the
         * mobile/desktop app writes. */
        uint8_t *out = NULL;
        size_t len = 0;
        if (sync_export_plain(a, &out, &len) == 0) {
            char hdr[192];
            int h = snprintf(hdr, sizeof hdr,
                "HTTP/1.0 200 OK\r\nConnection: close\r\n"
                "Content-Type: application/octet-stream\r\n"
                "Content-Disposition: attachment; filename=\"ais-export.aisb\"\r\n"
                "Content-Length: %zu\r\n\r\n", len);
            if (h > 0)
                write_all(fd, hdr, (size_t)h);
            write_all(fd, (char *)out, len);
            free(out);
        } else {
            static const char e[] = "HTTP/1.0 500 Internal Server Error\r\n"
                "Connection: close\r\n\r\nexport failed\n";
            write_all(fd, e, sizeof(e) - 1);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/sync-folder") == 0) {
        /* One folder-sync pass: body = the shared folder path (a Syncthing / cloud
         * folder). Import every peer bundle, (re)write our own. Local single-user. */
        char *nd = body;
        size_t bl;
        while (*nd == ' ' || *nd == '\t') nd++;
        bl = strlen(nd);
        while (bl > 0 && (nd[bl-1] == '\r' || nd[bl-1] == '\n' ||
                          nd[bl-1] == ' '  || nd[bl-1] == '\t'))
            nd[--bl] = '\0';
        /* NB: `force` is parsed in the query loop above -- by the time an endpoint
         * runs, the loop has walked `query` to NULL. */
        int frc = (nd[0] == '\0') ? -1
                : sync_folder_once_force(a, nd, force);
        if (frc == 0) {
            /* Remember it HERE, in <index>/syncfolder: where the app keeps it and
             * what doc/SYNC.md documents, and not in localStorage, which the CLI and
             * the app cannot see and clearing browser data wipes. Written only after
             * a pass that worked, so a bad path is never persisted. */
            serve_save_syncfolder(a, nd);
            send_head(fd, "text/plain");
            write_all(fd, "synced\n", 7);
        } else {
            /* Name the reason: the user cannot tell a typo from an unmounted drive
             * from a read-only share, and each has a different remedy. */
            const char *why;
            char head[256];
            switch (frc) {
            case AIS_FOLDER_MISSING:   why = "no such folder"; break;
            case AIS_FOLDER_NOTDIR:    why = "not a folder";   break;
            case AIS_FOLDER_STAT:      why = "cannot read that folder"; break;
            case AIS_FOLDER_STRANGER:  why = "folder empty";  break;
            case AIS_FOLDER_NOWRITE:   why = "cannot write";   break;
            default:                   why = "folder sync failed"; break;
            }
            snprintf(head, sizeof head, "HTTP/1.0 400 Bad Request\r\n"
                     "Connection: close\r\n\r\n%s\n", why);
            write_all(fd, head, strlen(head));
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/import-bundle") == 0) {
        /* Upload a plaintext .aisb bundle and merge it (same tombstone-union LWW
         * merge as live sync). The body can exceed the initial read buffer, so
         * read the full Content-Length. */
        long clen = body_len;
        if (clen <= 0 || clen > 64L * 1024 * 1024) {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\nbad upload\n";
            write_all(fd, e, sizeof(e) - 1);
        } else {
            uint8_t *data = malloc((size_t)clen);
            if (data == NULL) {
                static const char e[] = "HTTP/1.0 500 Internal Server Error\r\n"
                    "Connection: close\r\n\r\nout of memory\n";
                write_all(fd, e, sizeof(e) - 1);
            } else {
                size_t have = (size_t)(n - (body - buf));   /* body bytes already read */
                size_t got = have < (size_t)clen ? have : (size_t)clen;
                memcpy(data, body, got);
                while (got < (size_t)clen) {
                    ssize_t k = SOCK_READ(fd, (char *)data + got, (size_t)clen - got);
                    if (k <= 0) break;
                    got += (size_t)k;
                }
                if (got == (size_t)clen && sync_import_plain(a, data, (size_t)clen) == 0) {
                    send_head(fd, "text/plain");
                    write_all(fd, "merged\n", 7);
                } else {
                    static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                        "Connection: close\r\n\r\nimport failed\n";
                    write_all(fd, e, sizeof(e) - 1);
                }
                free(data);
            }
        }
#endif
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/import-links") == 0) {
        /* Upload a bookmarks HTML or a links CSV and file its links (import.h).
         * The body streams into a temp file in 4 KB pieces, so a megabyte export
         * costs no buffer, and the importer reads a FILE; the cap is the wire's
         * (AIS_SYNC_MAX_BLOB), so a stray upload cannot fill the temp directory.
         * "imported N skipped M new K under MARKER" (K = records that did not
         * exist before), or 400 with the reason. */
        long clen = body_len;
        if (clen <= 0 || (unsigned long)clen > AIS_SYNC_MAX_BLOB) {
            static const char e[] = "HTTP/1.0 400 Bad Request\r\n"
                "Connection: close\r\n\r\nbad upload\n";
            write_all(fd, e, sizeof(e) - 1);
        } else {
            FILE *tf = ais_tmpfile();
            size_t have = (size_t)(n - (body - buf));   /* body bytes already read */
            size_t got = have < (size_t)clen ? have : (size_t)clen;
            const char *marker = "";
            long put = -1, skipped = 0, n0 = 0, n1 = 0;
            if (tf != NULL && fwrite(body, 1, got, tf) == got) {
                char chunk[4096];
                while (got < (size_t)clen) {
                    size_t want = (size_t)clen - got;
                    ssize_t k;
                    if (want > sizeof chunk) want = sizeof chunk;
                    k = SOCK_READ(fd, chunk, want);
                    if (k <= 0 || fwrite(chunk, 1, (size_t)k, tf) != (size_t)k) break;
                    got += (size_t)k;
                }
                if (got == (size_t)clen) {
                    rewind(tf);
                    if (ais_count_live(a, &n0) != 0) n0 = -1;
                    put = import_links_fp(a, tf, &skipped, &marker);
                    if (n0 < 0 || ais_count_live(a, &n1) != 0) n1 = n0;
                }
            }
            if (tf != NULL) fclose(tf);
            if (put >= 0) {
                char line[96];
                int w = snprintf(line, sizeof line, "imported %ld skipped %ld new %ld under %s\n",
                                 put, skipped, n1 - n0, marker);
                send_head(fd, "text/plain");
                write_all(fd, line, (size_t)w);
            } else {
                static const char h[] = "HTTP/1.0 400 Bad Request\r\nConnection: close\r\n\r\n";
                const char *why =
                    (put == AIS_IMPORT_NOURL) ? "no url column: expected a Pocket, Instapaper or "
                                                "Raindrop .csv, or a bookmarks .html" :
                    (put == AIS_IMPORT_UTF16) ? "UTF-16 text: save it as UTF-8 first" :
                    (put == AIS_IMPORT_ZIP)   ? "a zip: open it, then pick the .csv inside" :
                                                "import failed";
                write_all(fd, h, sizeof(h) - 1);
                write_all(fd, why, strlen(why));
                write_all(fd, "\n", 1);
            }
        }
    } else if (strcmp(method, "GET") == 0) {
        /* an external asset (e.g. /style.css) if $AIS_WEB (else gui/web) has it;
         * the root falls back to the embedded page so the binary still works
         * with no files. */
        const char *name = (strcmp(path, "/") == 0) ? "index.html" : path + 1;
        if (serve_asset(fd, name)) {
            /* served from disk */
        } else if (strcmp(name, "index.html") == 0) {
            send_head(fd, "text/html");
            write_all(fd, PAGE, sizeof(PAGE) - 1);
        } else {
            not_found(fd);
        }
    } else {
        not_found(fd);
    }
}

/* One request, whose body can carry a password: the buffer is wiped after it,
 * however it ended. */
static void handle(ais *a, int fd)
{
    static char req[AIS_LINE_MAX];

    handle_req(a, fd, req);
    secret_wipe(req, sizeof req);
}

int ais_serve(ais *a, int port)
{
    int sfd, cfd, yes = 1;
    struct sockaddr_in addr;

#ifdef _WIN32
    ais_net_init();             /* WSAStartup before any socket call */
#else
    signal(SIGPIPE, SIG_IGN);   /* a client hangup must not kill the server */
#ifdef SERVE_HAVE_SYNC
    signal(SIGCHLD, sync_on_sigchld);   /* reap the Host child -> no zombies */
#endif
#endif

    sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0)
        return -1;
    setsockopt(sfd, SOL_SOCKET, AIS_SO_REUSE, (const char *)&yes, sizeof(yes));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   /* 127.0.0.1 only */
    addr.sin_port = htons((unsigned short)port);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        SOCK_CLOSE(sfd);
        return -1;
    }
    if (listen(sfd, 16) != 0) {
        SOCK_CLOSE(sfd);
        return -1;
    }
    /* Print the port getsockname reports, not the argument: the URL on screen
     * is then always the one actually bound. */
    {
        struct sockaddr_in me;
        socklen_t ml = sizeof me;
        if (getsockname(sfd, (struct sockaddr *)&me, &ml) == 0)
            port = (int)ntohs(me.sin_port);
    }
    fprintf(stderr, "ais serve: http://127.0.0.1:%d/  (Ctrl-C to stop)\n", port);

    /* best-effort: open the page in the user's browser (GUI-wrapper behaviour).
     * macOS `open`, Linux `xdg-open`; ignored if neither exists. AIS_NO_OPEN
     * suppresses it, for agents, screenshots, scripts and CI that drive the server
     * headlessly and must not spawn a browser window. */
    if (getenv("AIS_NO_OPEN") == NULL) {
        char cmd[224];
        int rc;
#ifdef _WIN32
        snprintf(cmd, sizeof(cmd), "start \"\" http://127.0.0.1:%d/", port);
#else
        snprintf(cmd, sizeof(cmd),
                 "{ xdg-open 'http://127.0.0.1:%d/' || open 'http://127.0.0.1:%d/'; }"
                 " >/dev/null 2>&1 &",
                 port, port);           /* xdg-open: Linux, open: macOS */
#endif
        rc = system(cmd);
        (void)rc;
    }

    for (;;) {
        cfd = accept(sfd, NULL, NULL);
        if (cfd < 0)
            continue;
        /* Bound every recv on this connection. The loop is single-threaded, so one
         * accepted client that sends nothing -- a browser's preconnect socket, or a
         * peer that announces a Content-Length then withholds the body -- would park
         * the sole thread in recv() forever and wedge the whole GUI. A timed-out read
         * returns <=0, which handle() treats as a dropped client, so the loop
         * recovers. This bounds the stall; it does not make handling concurrent (sync
         * Host state lives in this process's globals, so per-connection forking is
         * out). Localhost requests arrive in milliseconds, so 5s is far above any
         * real client. */
#ifdef _WIN32
        {
            DWORD tv = 5000;   /* ms */
            setsockopt((SOCKET)cfd, SOL_SOCKET, SO_RCVTIMEO,
                       (const char *)&tv, sizeof(tv));
        }
#else
        {
            struct timeval tv;
            tv.tv_sec = 5;
            tv.tv_usec = 0;
            setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
#endif
        handle(a, cfd);
        SOCK_CLOSE(cfd);
    }
    /* not reached */
}
