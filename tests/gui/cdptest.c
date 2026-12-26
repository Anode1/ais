/* cdptest.c -- the click-and-assert interaction test for `ais --serve`, driven
 * through the C CDP client (cdp.c). Unlike ui.sh (static dump-dom: the controls
 * exist), this exercises the real input+fetch path: focus the search box, TYPE
 * a key, press Enter, and assert the seeded record renders in the results.
 *
 * The server and Chrome are started by inter.sh; this program only attaches.
 *   argv: cdptest CHROME_HOST CHROME_PORT SERVER_URL
 * Exit 0 = all passed, 1 = a failure, 2 = usage. */
#include "cdp.h"
#include <stdio.h>
#include <stdlib.h>

static int pass = 0, fail = 0;
/* the value of a boolean expression; cdp_eval_bool's own return says only that it evaluated */
static int truthy(cdp *c, const char *js) { int v = 0; return cdp_eval_bool(c, js, &v) == 0 && v; }
static void ok(const char *label, int cond) {
    if (cond) { pass++; printf("  ok   %s\n", label); }
    else      { fail++; printf("  FAIL %s\n", label); }
}

/* the record inter.sh seeds under key "venice" */
#define SEEDED "example.org/venice"
#define HIT    "document.getElementById('out').innerText.indexOf('" SEEDED "')>=0"

#define RUN(js) cdp_eval_bool(c, "(function(){" js ";return true})()", &(int){0})
#define EL(id) "document.getElementById('" id "')"
/* the row showing S, a button of it by its label, and the open editor */
#define ROWOF(s) "[].filter.call(document.querySelectorAll('#out .hit'),function(r){return r.innerText.indexOf('" s "')>=0})[0]"
#define PRESS(row, label) "[].filter.call(" row ".querySelectorAll('button'),function(b){return b.textContent==='" label "'})[0].click()"
#define EDROW "document.querySelector('.hit.editing')"
#define EDTA "document.querySelector('.hit.editing textarea')"

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);   /* line-buffered: visible under a pipe */
    if (argc < 4) { fprintf(stderr, "usage: %s CHROME_HOST CHROME_PORT SERVER_URL\n", argv[0]); return 2; }
    const char *host = argv[1]; int port = atoi(argv[2]); const char *url = argv[3];

    cdp *c = cdp_open(host, port);
    if (!c) { fprintf(stderr, "cdptest: cannot attach to Chrome at %s:%s\n", host, argv[2]); return 1; }

    ok("navigate to --serve page", cdp_navigate(c, url) == 0);
    ok("page loaded (#q present)", cdp_wait_bool(c, "!!document.getElementById('q')", 5000) == 0);

    /* Cold open with NO hash must land on the timeline, which lists the seeded
     * record. The PWA shipped a "Loading..." hang here because the harness only
     * ever reached views by hash or by setView. */
    ok("cold open (no hash) renders the timeline", cdp_wait_bool(c, HIT, 5000) == 0);
    ok("no stuck Loading...", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('Loading')<0", 3000) == 0);

    /* ---- the Due group (doc/dev/GUI.md, "The Due group") ----------------
     * inter.sh seeds one record under due:2020 and one under due:2099. A cold
     * open lists the first at the top under a "Due" header, in its day group
     * too, with the key on its tag line and Done/Later in its menu. Done hides
     * it at once behind the delete's Undo window and sends nothing until the
     * window lapses; the commit detaches the key and the record stays. */
#define DUEROW "[].slice.call(document.querySelectorAll('#due .hit')).filter(function(r){return r.innerText.indexOf('tank-flush')>=0})[0]"
#define TANKROWS "[].slice.call(document.querySelectorAll('#out .hit')).filter(function(r){return r.innerText.indexOf('tank-flush')>=0})"
    ok("the Due group heads the timeline", cdp_wait_bool(c,
        "(function(){var g=document.getElementById('out').firstElementChild;"
        "return !!g&&g.id==='due'&&g.firstElementChild.className==='daygroup'&&g.firstElementChild.textContent==='Due'})()", 5000) == 0);
    ok("with the due record in it", truthy(c, "!!" DUEROW));
    ok("its tag line shows the due key", truthy(c, DUEROW ".querySelector('.meta').textContent.indexOf('due:2020')>=0"));
    ok("the record keeps its place in its day group", truthy(c, TANKROWS ".length===2"));
    ok("a record dated ahead is not in the group", truthy(c,
        "document.getElementById('due').innerText.indexOf('tank-later')<0&&" HIT));
    ok("the count is the timeline's, not the group's", cdp_wait_bool(c,
        "document.getElementById('count').textContent==='4 items'", 3000) == 0);
    cdp_eval_bool(c, "(function(){" DUEROW ".querySelector('.actbtn').click();return true})()", &(int){0});
    ok("its menu offers Done and Later above edit tags", cdp_wait_bool(c,
        "(function(){var b=[].slice.call(" DUEROW ".querySelectorAll('.actmenu .actbtn')).map(function(x){return x.textContent});"
        "return b.indexOf('Done')>=0&&b.indexOf('Later')===b.indexOf('Done')+1&&b.indexOf('edit tags')===b.indexOf('Later')+1})()", 3000) == 0);
    /* a row with no due key offers neither */
    ok("a row without a due key offers neither", truthy(c,
        "(function(){var r=[].slice.call(document.querySelectorAll('#out .hit')).filter(function(r){return r.innerText.indexOf('tank-later')>=0})[0];"
        "return !!r&&r.querySelectorAll('.actbtn.due').length===0})()"));
    cdp_eval_bool(c, "(function(){[].slice.call(" DUEROW ".querySelectorAll('.actbtn')).filter(function(x){return x.textContent==='Done'})[0].click();return true})()", &(int){0});
    ok("Done hides the group at once", cdp_wait_bool(c,
        "document.getElementById('due').style.display==='none'", 3000) == 0);
    ok("behind 'Done' with Undo", cdp_wait_bool(c,
        "!document.getElementById('toast').hidden&&document.getElementById('toast').firstChild.textContent==='Done'"
        "&&!document.getElementById('toastundo').hidden", 3000) == 0);
    ok("and nothing was sent yet",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/due')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('tank-flush')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('toastundo').click();return true})()", &(int){0});
    ok("Undo brings the group back", cdp_wait_bool(c,
        "document.getElementById('due').style.display===''&&" DUEROW ".style.display===''", 3000) == 0);
    cdp_eval_bool(c, "(function(){[].slice.call(" DUEROW ".querySelectorAll('.actbtn')).filter(function(x){return x.textContent==='Done'})[0].click();delFlush();return true})()", &(int){0});
    ok("a committed Done detaches the key",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/due')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('tank-flush')<0", 5000) == 0);
    ok("and the group is gone", cdp_wait_bool(c, "!document.getElementById('due')", 5000) == 0);
    ok("the record is still in its day group", truthy(c, TANKROWS ".length===1"));
    ok("under its other key, without the due key", truthy(c,
        "(function(){var m=" TANKROWS "[0].querySelector('.meta').textContent;return m.indexOf('tank')>=0&&m.indexOf('due:')<0})()"));
    ok("and its menu no longer offers Done", truthy(c, TANKROWS "[0].querySelectorAll('.actbtn.due').length===0"));
    /* Later: the button turns into a date input, and a chosen day rewrites the
     * key to due:YYYY-MM-DD at once, so the record leaves the group */
    cdp_eval_bool(c, "(function(){window.__p=0;fetch('/api/put?keys='+encodeURIComponent('boat due:2021-06'),{method:'POST',body:'https://example.org/boat-service'})"
                     ".then(function(){window.__p=1});return true})()", &(int){0});
    cdp_wait_bool(c, "window.__p===1", 5000);
    cdp_eval_bool(c, "(function(){setView('timeline');return true})()", &(int){0});
#define BOATROW "[].slice.call(document.querySelectorAll('#due .hit')).filter(function(r){return r.innerText.indexOf('boat-service')>=0})[0]"
    ok("a reload lists a new due record in the group", cdp_wait_bool(c, "!!" BOATROW, 5000) == 0);
    cdp_eval_bool(c, "(function(){" BOATROW ".querySelector('.actbtn').click();"
                     "[].slice.call(" BOATROW ".querySelectorAll('.actbtn')).filter(function(x){return x.textContent==='Later'})[0].click();return true})()", &(int){0});
    ok("Later opens a date input in the row", cdp_wait_bool(c,
        BOATROW ".querySelector('input[type=date]')!==null", 3000) == 0);
    cdp_eval_bool(c, "(function(){var i=" BOATROW ".querySelector('input[type=date]');i.value='2031-03-09';i.dispatchEvent(new Event('change'));return true})()", &(int){0});
    ok("a chosen day takes the record out of the group", cdp_wait_bool(c, "!document.getElementById('due')", 5000) == 0);
    ok("and rewrote the key to that day",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=boat')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('boat-service')>=0", 5000) == 0 &&
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=due:2031-03-09')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('boat-service')>=0", 5000) == 0);
    ok("its day-group row shows the new key", truthy(c,
        "(function(){var r=[].slice.call(document.querySelectorAll('#out .hit')).filter(function(r){return r.innerText.indexOf('boat-service')>=0})[0];"
        "var m=r.querySelector('.meta').textContent;return m.indexOf('due:2031-03-09')>=0&&m.indexOf('due:2021-06')<0})()"));

    /* ---- the due date helper (doc/dev/GUI.md, "The due date helper") ----
     * A calendar button at the right end of the Add sheet's Tags field and of
     * the Edit dialog's field opens a date input; a headless picker cannot be
     * driven, so the cases set the input's value and fire its change. */
#define CALBTN(id) "(function(){var b=document.getElementById('" id "');return !!b&&b.type==='button'&&b.className==='cal'" \
                   "&&b.getAttribute('aria-label')==='Remind me on a day'&&b.title==='Remind me on a day'})()"
#define PICK(id, day) "(function(){var d=document.getElementById('" id "');d.value='" day "';d.dispatchEvent(new Event('change'));return true})()"
    ok("the Tags field carries the calendar button", truthy(c, CALBTN("vkcal")));
    ok("inside the field, after the input", truthy(c,
        "document.getElementById('vkcal').parentNode.id==='vkwrap'&&document.getElementById('vkcal').previousElementSibling.id==='vk'"));
    ok("the Edit field carries it too", truthy(c, CALBTN("edcal")));
    ok("beside its input", truthy(c, "document.getElementById('edcal').previousElementSibling.id==='edtag'"));
    ok("each has a date input of its own", truthy(c,
        "document.getElementById('vkdate').type==='date'&&document.getElementById('eddate').type==='date'"));
    cdp_eval_bool(c, "(function(){openSheet();document.getElementById('vk').value='alpha';return true})()", &(int){0});
    cdp_eval_bool(c, PICK("vkdate", "2027-04-15"), &(int){0});
    ok("a chosen day is appended to the typed tags", truthy(c, "document.getElementById('vk').value==='alpha due:2027-04-15'"));
    cdp_eval_bool(c, PICK("vkdate", "2028-01-02"), &(int){0});
    ok("a second day replaces the first", truthy(c, "document.getElementById('vk').value==='alpha due:2028-01-02'"));
    cdp_eval_bool(c, "(function(){document.getElementById('vk').value='due:2027-04 beta';return true})()", &(int){0});
    cdp_eval_bool(c, PICK("vkdate", "2028-01-02"), &(int){0});
    ok("a typed month is replaced in place", truthy(c, "document.getElementById('vk').value==='due:2028-01-02 beta'"));
    cdp_eval_bool(c, PICK("vkdate", ""), &(int){0});
    ok("no day chosen changes nothing", truthy(c, "document.getElementById('vk').value==='due:2028-01-02 beta'"));
    cdp_eval_bool(c, "(function(){document.getElementById('vk').value='';return true})()", &(int){0});
    cdp_eval_bool(c, PICK("vkdate", "2028-01-02"), &(int){0});
    ok("an empty field gets the tag alone", truthy(c, "document.getElementById('vk').value==='due:2028-01-02'"));
    cdp_eval_bool(c, "(function(){document.getElementById('v').value='https://example.org/dentist';document.getElementById('save').click();return true})()", &(int){0});
    ok("the sheet saves with the tag", cdp_wait_bool(c, "document.getElementById('sheet').hidden", 5000) == 0 &&
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=due:2028-01-02')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()", &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('dentist')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='';return true})()", &(int){0});   /* a save fills the search box */
    /* Edit: the day becomes a chip through the typed token's path, taking the
     * text left in the field with it; a second day replaces the chip */
    cdp_eval_bool(c, "(function(){openEdit(2);return true})()", &(int){0});
    cdp_wait_bool(c, "document.getElementById('edchips').children.length===2", 5000);
#define EDCHIPS "[].map.call(document.getElementById('edchips').children,function(x){return x.firstChild.textContent}).join(' ')"
    cdp_eval_bool(c, "(function(){window.__c=" EDCHIPS ";document.getElementById('edtag').value='pending';return true})()", &(int){0});
    cdp_eval_bool(c, PICK("eddate", "2029-05-06"), &(int){0});
    ok("a chosen day becomes a chip, with the typed tag", truthy(c, EDCHIPS "===window.__c+' pending due:2029-05-06'"));
    ok("and the field is empty", truthy(c, "document.getElementById('edtag').value===''"));
    cdp_eval_bool(c, PICK("eddate", "2029-07-08"), &(int){0});
    ok("a second day replaces the chip", truthy(c, EDCHIPS "===window.__c+' pending due:2029-07-08'"));
    cdp_eval_bool(c, "(function(){document.getElementById('edcancel').click();return true})()", &(int){0});
    ok("Cancel keeps the record as it was", cdp_wait_bool(c, "document.getElementById('editsheet').hidden", 3000) == 0 &&
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/keys?id=2')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t.trim()});return true})()", &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k==='venice trip'||window.__k==='trip venice'", 5000) == 0);

    /* The page now OPENS on Recent (which lists every record), so switch to the
     * empty Search view first to establish the "absent until queried" baseline. */
    cdp_eval_bool(c, "(function(){setView('recall');return true})()", &(int){0});
    int before = -1;
    cdp_wait_bool(c, "!" HIT, 3000);            /* let the recall view settle empty */
    cdp_eval_bool(c, HIT, &before);
    ok("record absent before query (control)", before == 0);

    int typed = cdp_eval_bool(c, "(function(){document.getElementById('q').focus();return true})()", &(int){0}) == 0
             && cdp_insert_text(c, "venice") == 0
             && cdp_wait_bool(c, "document.getElementById('q').value==='venice'", 2000) == 0;
    ok("focus + type 'venice' into #q", typed);

    ok("press Enter", cdp_key(c, "Enter") == 0);
    ok("seeded record renders in #out after Enter", cdp_wait_bool(c, HIT, 5000) == 0);
    /* 2 records under 'venice', one holding two links: recall lists LINKS, so it
     * says 3 here. The delete modal counts RECORDS and says 2 -- see below. */
    ok("count shows the results", cdp_wait_bool(c,
        "document.getElementById('count').textContent.indexOf('3 result')>=0", 3000) == 0);
    /* the count is the count: no timing figure beside it */
    ok("the count carries no ms figure", cdp_wait_bool(c,
        "document.getElementById('count').textContent==='3 results'", 3000) == 0);

    /* ---- the filter row: two chips under the search field --------------- */
    ok("the filter row holds Any tag and Date", cdp_wait_bool(c,
        "document.getElementById('anyk').tagName==='BUTTON'"
        "&&document.getElementById('anyk').textContent==='Any tag'"
        "&&document.getElementById('datebtn').textContent==='Date'", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('anyk').click();return true})()", &(int){0});
    ok("Any tag shows its pressed state", cdp_wait_bool(c,
        "document.getElementById('anyk').getAttribute('aria-pressed')==='true'", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('anyk').click();return true})()", &(int){0});
    ok("and releases it", cdp_wait_bool(c,
        "document.getElementById('anyk').getAttribute('aria-pressed')==='false'", 3000) == 0);
    /* each chip shows only on the view it acts on: Any tag on Search, Date on
     * Recent, neither on Tags */
    ok("on Search the Date chip is hidden", cdp_wait_bool(c,
        "view==='recall'&&document.getElementById('anyk').hidden===false"
        "&&document.getElementById('datebtn').parentNode.hidden===true", 3000) == 0);
    cdp_eval_bool(c, "(function(){setView('tags');return true})()", &(int){0});
    ok("on Tags the filter row is hidden", cdp_wait_bool(c,
        "document.getElementById('filters').hidden===true", 3000) == 0);
    cdp_eval_bool(c, "(function(){setView('timeline');return true})()", &(int){0});
    ok("on Recent the Date chip shows and Any tag is hidden", cdp_wait_bool(c,
        "document.getElementById('filters').hidden===false"
        "&&document.getElementById('datebtn').parentNode.hidden===false"
        "&&document.getElementById('anyk').hidden===true", 3000) == 0);
    ok("the date inputs start closed", cdp_wait_bool(c,
        "document.getElementById('tlrange').hidden===true", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('datebtn').click();return true})()", &(int){0});
    ok("Date opens the date inputs", cdp_wait_bool(c,
        "document.getElementById('tlrange').hidden===false&&view==='timeline'", 3000) == 0);
    cdp_eval_bool(c, "(function(){var f=document.getElementById('tlfrom'),t=document.getElementById('tlto');"
                     "f.value='2026-08-12';t.value='2026-08-20';t.dispatchEvent(new Event('change'));return true})()",
                  &(int){0});
    ok("a set range names itself on the chip", cdp_wait_bool(c,
        "document.getElementById('datebtn').textContent==='12\u201320 Aug'"
        "&&document.getElementById('tlclear').hidden===false", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('tlclear').click();return true})()", &(int){0});
    ok("its clear button resets the chip", cdp_wait_bool(c,
        "document.getElementById('datebtn').textContent==='Date'"
        "&&document.getElementById('tlclear').hidden===true"
        "&&document.getElementById('tlfrom').value===''", 3000) == 0);
    ok("and the timeline lists everything again", cdp_wait_bool(c, HIT, 5000) == 0);

    /* ---- the header menu: the library path only in its dialog ------------ */
    ok("the main view shows no library path", cdp_wait_bool(c,
        "document.getElementById('storesheet').hidden===true"
        "&&document.getElementById('storesheet').contains(document.getElementById('store'))", 3000) == 0);
    ok("the header menu starts closed", cdp_wait_bool(c,
        "document.getElementById('menu').hidden===true", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('menubtn').click();return true})()", &(int){0});
    ok("the header menu opens with its three items", cdp_wait_bool(c,
        "(function(){var m=document.getElementById('menu');if(m.hidden)return false;var t=m.innerText;"
        "return t.indexOf('Free up space')>=0&&t.indexOf('Sync & backup')>=0&&t.indexOf('Switch library')>=0})()",
        3000) == 0);
    ok("the menu ends with the version line a bug report needs", cdp_wait_bool(c,
        "(function(){var v=document.getElementById('ver');"
        "return !v.hidden&&/^engine: \\S+ · format: v\\d+$/.test(v.textContent)})()", 3000) == 0);
    ok("above it, how many items the library holds", cdp_wait_bool(c,
        "(function(){var n=document.getElementById('cnt');"
        "return !n.hidden&&/^(1 item|\\d+ items) in this library$/.test(n.textContent)})()", 3000) == 0);
    ok("its button is a 48px target", cdp_wait_bool(c,
        "document.getElementById('menubtn').getBoundingClientRect().height>=48", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('storebtn').click();return true})()", &(int){0});
    ok("Switch library shows the path in its dialog", cdp_wait_bool(c,
        "document.getElementById('menu').hidden===true"
        "&&document.getElementById('storesheet').hidden===false"
        "&&document.getElementById('store').textContent.charAt(0)==='/'", 5000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('storecancel').click();return true})()", &(int){0});
    ok("and Cancel closes it", cdp_wait_bool(c,
        "document.getElementById('storesheet').hidden===true", 3000) == 0);

    /* ---- the two tag-level actions ------------------------------------
     * They sit one tap apart and are opposite in consequence, so the guard on
     * the destructive one is driven for real: open it, confirm it ships
     * disabled, type a WRONG name (still disabled), type the right one (now
     * enabled), then take the escape hatch instead and assert nothing died. */
    cdp_eval_bool(c, "(function(){location.hash='#tags';setView('tags');return true})()", &(int){0});
    ok("tags view lists the tag", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('venice')>=0", 5000) == 0);
    /* both tag actions sit behind the row's trailing menu, closed until asked */
#define VROW "(function(){var r=null;[].forEach.call(document.querySelectorAll('.taglink'),function(b){" \
             "if(b.textContent==='venice')r=b.parentNode});return r})()"
    ok("the row's actions start hidden", cdp_wait_bool(c,
        VROW ".querySelector('.pop').hidden===true", 3000) == 0);
    ok("the row is 56px tall", cdp_wait_bool(c,
        VROW ".getBoundingClientRect().height>=56", 3000) == 0);
    cdp_eval_bool(c, "(function(){" VROW ".querySelector('.tagmenu').click();return true})()", &(int){0});
    /* the labels are the defence: safe one names the TAG, destructive one the ITEMS */
    ok("the row menu opens with 'Remove tag'", cdp_wait_bool(c,
        VROW ".querySelector('.pop').hidden===false"
        "&&" VROW ".querySelector('.pop').innerText.indexOf('Remove tag')>=0", 3000) == 0);
    /* the tag badge and the destructive label both count RECORDS (2), not the 3
     * links recall shows: a destructive label must match what actually goes */
    ok("its destructive item names the items", cdp_wait_bool(c,
        VROW ".querySelector('.pop').innerText.indexOf('Delete 2 items')>=0", 3000) == 0);

    /* the destructive item deletes nothing by itself: it opens the typed confirm */
    cdp_eval_bool(c, "(function(){" VROW ".querySelector('.pop .danger').click();return true})()", &(int){0});
    ok("delete sheet opens", cdp_wait_bool(c,
        "!document.getElementById('dsheet').hidden", 5000) == 0);
    ok("and the menu closed behind it", cdp_wait_bool(c,
        VROW ".querySelector('.pop').hidden===true", 3000) == 0);
    ok("its title asks about the items", cdp_wait_bool(c,
        "document.getElementById('dstitle').textContent==='Delete these items?'", 3000) == 0);
    ok("its button counts them", cdp_wait_bool(c,
        "document.getElementById('dsgo').textContent==='Delete 2 items'", 3000) == 0);
    ok("it says the items go, not the tag", cdp_wait_bool(c,
        "document.querySelector('#dsheet .lead').textContent.indexOf('not the tag')>=0", 3000) == 0);
    ok("it warns about the OTHER tags", cdp_wait_bool(c,
        "document.getElementById('dsbody').textContent.indexOf('every other tag')>=0", 3000) == 0);
    ok("it previews what would go", cdp_wait_bool(c,
        "document.getElementById('dsprev').children.length===2", 3000) == 0);
    /* /api/get emits one line per LINK; one of these records holds two. Counting
     * lines said "Delete 3 records" beside a tag badge reading 2. */
    ok("a multi-link record counts ONCE", cdp_wait_bool(c,
        "document.getElementById('dsprev').innerText.indexOf('+1 more link')>=0", 3000) == 0);
    ok("confirm starts DISABLED", cdp_wait_bool(c,
        "document.getElementById('dsgo').disabled===true", 3000) == 0);

    cdp_eval_bool(c, "(function(){var i=document.getElementById('dsname');i.focus();return true})()", &(int){0});
    cdp_insert_text(c, "venise");                       /* one letter off */
    ok("a WRONG name leaves it disabled", cdp_wait_bool(c,
        "document.getElementById('dsname').value==='venise'&&document.getElementById('dsgo').disabled===true", 3000) == 0);
    cdp_eval_bool(c, "(function(){var i=document.getElementById('dsname');i.value='venice';"
                     "i.dispatchEvent(new Event('input'));return true})()", &(int){0});
    ok("the exact name enables it", cdp_wait_bool(c,
        "document.getElementById('dsgo').disabled===false", 3000) == 0);

    /* The escape hatch: whoever arrived here by mistake gets what they MEANT --
     * an untag, not a delete. It runs the same reversible undo window, so cancel
     * it afterwards and confirm the records are all still there. */
    cdp_eval_bool(c, "(function(){document.getElementById('dskeep').click();return true})()", &(int){0});
    ok("the escape hatch closes the delete sheet", cdp_wait_bool(c,
        "document.getElementById('dsheet').hidden===true", 3000) == 0);
    ok("it untags instead of deleting", cdp_wait_bool(c,
        "!document.getElementById('toast').hidden"
        "&&document.getElementById('toast').innerText.indexOf('Removed tag')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){delUndo();return true})()", &(int){0});   /* take it back */
    ok("Undo leaves everything as it was",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=venice')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('example.org/venice')>=0", 5000) == 0);

    /* ---- the edit sheet -------------------------------------------------
     * The keys editor used to be a prompt() asking the user to compose a
     * "-KEY" delta by hand -- and prompt() is silently disabled in an installed
     * PWA, so on the app page it did nothing at all. Drive the real thing:
     * open it, drop a key, add a key, save, and assert the DELTA landed. */
    cdp_eval_bool(c, "(function(){openEdit(2);return true})()", &(int){0});
    ok("edit sheet opens", cdp_wait_bool(c,
        "!document.getElementById('editsheet').hidden", 5000) == 0);
    /* the record's CURRENT keys as chips -- not a blank box to retype */
    ok("it shows the current keys as chips", cdp_wait_bool(c,
        "document.getElementById('edchips').children.length===2", 3000) == 0);
    ok("the chips are the record's keys", cdp_wait_bool(c,
        "document.getElementById('edchips').innerText.indexOf('venice')>=0"
        "&&document.getElementById('edchips').innerText.indexOf('trip')>=0", 3000) == 0);

    /* drop 'trip' by its chip button, and add 'canal' through the input */
    cdp_eval_bool(c, "(function(){var c=document.getElementById('edchips');"
                     "for(var i=0;i<c.children.length;i++)"
                     "if(c.children[i].textContent.indexOf('trip')===0){c.children[i].querySelector('button').click();return true}"
                     "return false})()", &(int){0});
    ok("removing a chip drops that key", cdp_wait_bool(c,
        "document.getElementById('edchips').children.length===1"
        "&&document.getElementById('edchips').innerText.indexOf('trip')<0", 3000) == 0);
    cdp_eval_bool(c, "(function(){var i=document.getElementById('edtag');i.value='canal';"
                     "i.dispatchEvent(new KeyboardEvent('keydown',{key:'Enter',bubbles:true}));return true})()", &(int){0});
    ok("typing a key and pressing Enter adds a chip", cdp_wait_bool(c,
        "document.getElementById('edchips').innerText.indexOf('canal')>=0", 3000) == 0);

    cdp_eval_bool(c, "(function(){document.getElementById('edsave').click();return true})()", &(int){0});
    ok("saving closes the sheet", cdp_wait_bool(c,
        "document.getElementById('editsheet').hidden===true", 5000) == 0);
    /* The delta really reached the engine, in both directions. cdp_eval_bool
     * needs a BOOLEAN, so the fetch parks its answer on window and the wait
     * polls that -- handing it a Promise just evaluates to "not a boolean". */
    ok("the added key now answers",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=canal')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('example.org/canal')>=0", 5000) == 0);
    ok("the removed key no longer answers",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=trip')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('example.org/canal')<0", 5000) == 0);
    /* and the record kept the key that was left alone */
    ok("the untouched key still answers",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=venice')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('example.org/canal')>=0", 5000) == 0);

    /* Edit text: the row's text becomes the editor in the same place, and the
     * save (/api/setvalue) keeps the record's id and its timeline slot */
    RUN("setView('timeline')");
#define VALOF(v) "[].filter.call(document.querySelectorAll('#out .val'),function(w){return w.val==='" v "'})[0]"
    cdp_wait_bool(c, "!!" VALOF("https://example.org/canal"), 5000);
    RUN(PRESS(VALOF("https://example.org/canal") ".parentNode", "edit text"));
    ok("edit text opens an editor in the row, on its text", cdp_wait_bool(c,
        "!!" EDTA "&&" EDTA ".value==='https://example.org/canal'&&document.activeElement===" EDTA, 5000) == 0);
    ok("with no sheet over the list", truthy(c, EL("editsheet") ".hidden"));
    ok("the row's menu and the Add button step aside", truthy(c,
        "getComputedStyle(" EDROW ".querySelector('.act')).display==='none'&&getComputedStyle(" EL("addbtn") ").display==='none'"));
    RUN(PRESS(EDROW, "Cancel"));
    ok("Cancel puts the text back", truthy(c, "!" EDTA "&&!!" VALOF("https://example.org/canal")));
    RUN("window.__same=" VALOF("https://example.org/canal") ".parentNode;" PRESS("window.__same", "edit text"));
    cdp_wait_bool(c, "!!" EDTA, 3000);
    RUN(EDTA ".value='https://example.org/canal-EDITED';" PRESS(EDROW, "Save"));
    ok("Save shows the new text in the same row", cdp_wait_bool(c,
        "!" EDTA "&&window.__same.isConnected&&window.__same.innerText.indexOf('canal-EDITED')>=0", 5000) == 0);
    ok("the edited value replaced the old one",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=venice')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('canal-EDITED')>=0", 5000) == 0);
    /* in PLACE: the old value is gone, and the record kept its id (2) */
    ok("the old value is gone", cdp_wait_bool(c,
        "window.__k.indexOf('example.org/canal\\n')<0", 3000) == 0);
    ok("the record kept its id", cdp_wait_bool(c,
        "window.__k.indexOf('2|https://example.org/canal-EDITED')>=0", 3000) == 0);

    /* UNTAG for real: every earlier tag assertion either declined the confirm or
     * only checked the wording, so the safe action's actual EFFECT -- the tag
     * goes, the records stay -- was never driven from a front end. */
    cdp_eval_bool(c, "(function(){location.hash='#tags';setView('tags');return true})()", &(int){0});
    ok("tags view shows the added key", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('canal')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){untagKey('canal',1);return true})()", &(int){0});
    /* a reversible action gets an undo WINDOW, not a modal: nothing has been sent
     * to the engine yet, so the Undo has something to undo */
    ok("untag opens an undo window", cdp_wait_bool(c,
        "!document.getElementById('toast').hidden"
        "&&document.getElementById('toast').innerText.indexOf(\"Removed tag 'canal'\")>=0", 5000) == 0);
    ok("it offers Undo", cdp_wait_bool(c,
        "!!document.getElementById('toastundo')", 3000) == 0);
    cdp_eval_bool(c, "(function(){delFlush();return true})()", &(int){0});   /* commit now */
    ok("the tag is gone",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=canal')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('canal-EDITED')<0", 5000) == 0);
    /* the whole point: the RECORD survived, still filed under its other key */
    ok("but the record survived under its other key",
       cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=venice')"
                        ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('canal-EDITED')>=0", 5000) == 0);

    /* ---- documents -----------------------------------------------------
     * A multi-line value is stored as one aisdoc:<base64> record, so the line
     * split cannot tear it apart. The page has to DECODE it: printing the marker
     * raw is what the app page used to do, and base64 is not a note. */
    cdp_eval_bool(c, "(function(){window.__d=null;fetch('/api/put?keys=notes',"
                     "{method:'POST',body:'line one\\nline two\\nline three'})"
                     ".then(function(r){return r.text()}).then(function(t){window.__d=t});return true})()",
                  &(int){0});
    ok("a multi-line note is stored", cdp_wait_bool(c,
        "window.__d!==null&&window.__d.indexOf('saved 1')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){setView('timeline');return true})()", &(int){0});
    ok("a document renders its text, not its base64", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('line one')>=0", 5000) == 0);
    ok("every line survives", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('line three')>=0", 3000) == 0);
    ok("the marker never reaches the screen", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('aisdoc:')<0", 3000) == 0);

    /* ---- editing the document ------------------------------------------
     * The editor opens on the FULL decoded text (never the aisdoc: marker or
     * the blobs/ path -- /api/doc supplies the body, since the row's preview
     * is bounded), newlines survive the save, and the same record shows the
     * new text after. */
    RUN(PRESS(ROWOF("line two"), "edit text"));
    ok("edit text opens on the note's decoded text", cdp_wait_bool(c,
        "!!" EDTA "&&" EDTA ".value==='line one\\nline two\\nline three'", 5000) == 0);
    RUN(EDTA ".value='line one\\nline 2 EDITED\\nline three\\nline four';" PRESS(EDROW, "Save"));
    ok("the edited note renders its new lines", cdp_wait_bool(c,
        "!" EDTA "&&document.getElementById('out').innerText.indexOf('line 2 EDITED')>=0"
        "&&document.getElementById('out').innerText.indexOf('line four')>=0", 5000) == 0);
    ok("still as text, not base64", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('aisdoc:')<0", 3000) == 0);
    /* Every way out but Save asks first when the text differs, and a refresh of
     * the view on screen waits for the editor. */
    RUN("window.__cf=0;window.confirm=function(m){window.__cf=m;return false};" PRESS(ROWOF("line 2 EDITED"), "edit text"));
    cdp_wait_bool(c, "!!" EDTA, 5000);
    RUN(EDTA ".value+='!';setView(view)");
    ok("a refresh leaves an edited note alone, unasked", truthy(c, "!!" EDTA "&&window.__cf===0"));
    RUN("setView('tags')");
    ok("leaving the view asks, and No stays", truthy(c, "window.__cf==='Discard your changes?'&&!!" EDTA "&&view==='timeline'"));
    RUN("window.__cf=0;" PRESS(EDROW, "Cancel"));
    ok("so does Cancel", truthy(c, "window.__cf==='Discard your changes?'&&!!" EDTA "&&/line four!$/.test(" EDTA ".value)"));
    cdp_key(c, "Escape");
    ok("Escape keeps an edited note", truthy(c, "!!" EDTA));
    /* a server refusal shows the server's sentence and keeps the editor */
    RUN("window.__alert=null;window.alert=function(m){window.__alert=m};edOpen.old='not-the-old-value';" PRESS(EDROW, "Save"));
    ok("a refused text edit shows the server's sentence", cdp_wait_bool(c,
        "window.__alert==='Couldn\\'t update the text.'", 5000) == 0);
    ok("and keeps the editor open with the text", truthy(c, "!!" EDTA "&&/line four!$/.test(" EDTA ".value)&&!" EDTA ".readOnly"));
    RUN(EDTA ".value='  ';window.__alert=null;" PRESS(EDROW, "Save"));
    ok("a blank text is refused", truthy(c, "window.__alert==='Type something first.'&&!!" EDTA));
    RUN(EDTA ".value=edOpen.orig+'!';window.confirm=function(){return true};setView('tags')");
    ok("Yes discards and goes", cdp_wait_bool(c, "view==='tags'&&!" EDTA, 3000) == 0);
    RUN("setView('timeline')");
    ok("and the note kept its text", cdp_wait_bool(c,
        "!!" ROWOF("line 2 EDITED") "&&" ROWOF("line 2 EDITED") ".innerText.indexOf('four!')<0", 5000) == 0);
    /* The Edit tags sheet refuses as the Add sheet does: a tag over 255 bytes in
     * the same sentence, before anything is sent, with the sheet kept open. */
    RUN("window.__alert=null;" PRESS(ROWOF("line 2 EDITED"), "edit tags"));
    cdp_wait_bool(c, "!document.getElementById('editsheet').hidden", 5000);
    cdp_eval_bool(c, "(function(){document.getElementById('edtag').value=new Array(131).join('\u0436');"
                     "edSave();return true})()", &(int){0});
    ok("an over-long tag in Edit is refused, in those words", cdp_wait_bool(c,
        "window.__alert==='One of your tags is too long (max 255 letters, fewer in other alphabets).'", 3000) == 0);
    ok("and the Edit sheet stays open", cdp_wait_bool(c,
        "!document.getElementById('editsheet').hidden", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('editsheet').hidden=true;return true})()", &(int){0});
    ok("and it is still ONE record",
       cdp_eval_bool(c, "(function(){window.__d2=null;fetch('/api/get?keys=notes')"
                        ".then(function(r){return r.text()}).then(function(t){window.__d2=t});return true})()",
                     &(int){0}) == 0 &&
       cdp_wait_bool(c, "window.__d2!==null&&window.__d2.split('\\n')"
                        ".filter(function(s){return s.length}).length===1", 5000) == 0);

    /* the same sum over every letter as the engine's test (c/tests.c) */
    ok("the page folds a tag's letters as the engine does", truthy(c,
       "(function(){var s=0n;for(var i=0;i<0x3000;i++)"
       "{var c=String.fromCharCode(i);s=(s*31n+BigInt(('./\\\\'.indexOf(c)<0?foldKey(c):c).codePointAt(0)))&0xFFFFFFFFn}"
       "return s===1221838772n})()"));

    /* ---- secrets -------------------------------------------------------
     * An encrypted record is opaque until a passphrase is given. Encryption is
     * server-side, so if the crypto module is not built there is nothing to
     * drive -- say so rather than fail a build that never had the feature. */
    cdp_eval_bool(c, "(function(){window.__e=null;fetch('/api/put?keys=wifi&enc=1',"
                     "{method:'POST',body:'pw123\\nwifi-Staff-2026\\nguest-Lobby-7'})"
                     ".then(function(r){return r.text()}).then(function(t){window.__e=t});return true})()",
                  &(int){0});
    cdp_wait_bool(c, "window.__e!==null", 5000);
    int haveEnc = 0;
    cdp_eval_bool(c, "window.__e!==null&&window.__e.indexOf('saved 1')>=0", &haveEnc);
    if (!haveEnc) {
        printf("  skip secrets (crypto module not built)\n");
    } else {
        cdp_eval_bool(c, "(function(){setView('timeline');return true})()", &(int){0});
        ok("a secret says it is locked", cdp_wait_bool(c,
            "document.getElementById('out').innerText.indexOf('locked')>=0", 5000) == 0);
        ok("its ciphertext never reaches the screen", cdp_wait_bool(c,
            "document.getElementById('out').innerText.indexOf('aisc:')<0", 3000) == 0);
        /* the row offers Unlock, and Unlock asks for the password INLINE:
         * prompt() is disabled in an installed PWA, so a prompt would do nothing */
        ok("Unlock opens a password field", cdp_eval_bool(c,
            "(function(){var h=document.querySelectorAll('.hit');"
            "for(var i=0;i<h.length;i++){var b=h[i].querySelector('button');"
            "if(b&&b.textContent==='Unlock'){b.click();return true}}return false})()",
            &(int){0}) == 0 &&
            cdp_wait_bool(c, "!!document.querySelector('.hit input[type=password]')", 3000) == 0);
        /* Show and Hide the typed password, and a word about Caps Lock */
#define PWROW "document.querySelector('.hit .val input')"
#define PWBTN(t) "[].filter.call(" PWROW ".closest('.unl').querySelectorAll('button'),function(b){return b.textContent==='" t "'})[0]"
        RUN(PWROW ".value='typed';" PWBTN("Show") ".click()");
        ok("Show shows the typed password", truthy(c, PWROW ".type==='text'&&" PWROW ".value==='typed'&&!!" PWBTN("Hide")));
        RUN(PWBTN("Hide") ".click()");
        ok("Hide hides it", truthy(c, PWROW ".type==='password'&&" PWROW ".value==='typed'&&!!" PWBTN("Show")));
#define CAPS(on) PWROW ".dispatchEvent(new KeyboardEvent('keydown',{key:'a',modifierCapsLock:" on "}))"
#define CAPSAID "/Caps Lock is on/.test(" PWROW ".closest('.unl').innerText)"
        ok("no word of Caps Lock while it is off", truthy(c, "!" CAPSAID));
        RUN(CAPS("true"));
        ok("Caps Lock says so", truthy(c, CAPSAID));
        RUN(CAPS("false"));
        ok("and stops saying so", truthy(c, "!" CAPSAID));
        /* a wrong password says so and keeps the field for another try */
        ok("a wrong password says so and keeps the field", cdp_eval_bool(c,
            "(function(){var p=document.querySelector('.hit input[type=password]');"
            "p.value='nope';var bs=p.closest('.unl').querySelectorAll('button');"
            "for(var i=0;i<bs.length;i++)if(bs[i].textContent==='Unlock'){bs[i].click();return true}"
            "return false})()", &(int){0}) == 0 &&
            cdp_wait_bool(c, "document.getElementById('out').innerText.indexOf('Wrong password. Try again.')>=0"
                             "&&!!document.querySelector('.hit input[type=password]')", 5000) == 0);
        ok("with the typed password still in it, selected", truthy(c,
            PWROW ".value==='nope'&&" PWROW ".selectionStart===0&&" PWROW ".selectionEnd===4"));
        ok("the right password shows the cleartext", cdp_eval_bool(c,
            "(function(){var p=document.querySelector('.hit input[type=password]');"
            "p.value='pw123';var bs=p.closest('.unl').querySelectorAll('button');"
            "for(var i=0;i<bs.length;i++)if(bs[i].textContent==='Unlock'){bs[i].click();return true}"
            "return false})()", &(int){0}) == 0 &&
            cdp_wait_bool(c, "document.getElementById('out').innerText.indexOf('wifi-Staff-2026')>=0",
                          5000) == 0);
        ok("a multi-line secret keeps its line breaks", truthy(c,
            "document.getElementById('out').innerText.indexOf('wifi-Staff-2026\\nguest-Lobby-7')>=0"));
        /* and offers to copy what was revealed -- the ciphertext row has no copy */
        ok("the revealed value can be copied", cdp_wait_bool(c,
            "document.getElementById('out').innerText.indexOf('copy')>=0", 3000) == 0);
        /* Issue #4: unlocking wiped the row, menu included; the cleartext row
         * keeps its menu with edit and delete, and locking again keeps one */
#define SECROW "[].slice.call(document.querySelectorAll('#out .hit')).filter(function(r){return r.innerText.indexOf('wifi-Staff-2026')>=0})[0]"
#define SECROW "[].slice.call(document.querySelectorAll('#out .hit')).filter(function(r){return r.innerText.indexOf('wifi-Staff-2026')>=0})[0]"
        ok("the unlocked row keeps its menu", truthy(c,
            "(function(){var h=" SECROW ";return !!h&&h.querySelectorAll('.act').length===1&&!!h.querySelector('.meta')"
            "&&h.querySelector('.act').textContent.indexOf('edit')>=0&&h.querySelector('.act').textContent.indexOf('delete')>=0})()"));
        /* unlocked, its row menu is an ordinary note's; locked, it has neither
         * copy nor edit text */
#define MENU(row) "(function(r){var m=r.querySelector('.act .actbtn'),b=r.querySelector('.actmenu');b.hidden=true;m.click();" \
                  "var s=[].filter.call(b.children,function(x){return x.style.display!=='none'}).map(function(x){return x.textContent}).join();m.click();return s})(" row ")"
        ok("an unlocked note's menu is an ordinary note's", truthy(c,
            MENU(SECROW) "===" MENU(ROWOF("line 2 EDITED")) "&&/^copy,edit text,edit tags,/.test(" MENU(SECROW) ")"));
        RUN("editVal(" SECROW ".querySelector('.val'))");
        ok("and its edit text opens the unlocked text", cdp_wait_bool(c, "!!" EDTA "&&" EDTA ".value==='wifi-Staff-2026\\nguest-Lobby-7'", 3000) == 0);
        RUN(PRESS(EDROW, "Cancel"));
        /* editing it: the text it was opened to, in the same place, saved under
         * the same password with no second prompt */
        RUN(PRESS(SECROW, "edit text"));
        ok("an unlocked note opens in the editor, lines kept", cdp_wait_bool(c,
            "!!" EDTA "&&" EDTA ".value==='wifi-Staff-2026\\nguest-Lobby-7'", 3000) == 0);
        RUN(PRESS(EDROW, "Cancel"));
        ok("Cancel leaves it unlocked as it was", truthy(c, "!" EDTA "&&" SECROW ".innerText.indexOf('wifi-Staff-2026\\nguest-Lobby-7')>=0"));
        RUN("window.__old=" SECROW ".querySelector('.val').val;" PRESS(SECROW, "edit text"));
        cdp_wait_bool(c, "!!" EDTA, 3000);
        RUN(EDTA ".value='wifi-Staff-2026\\nguest-Lobby-8';" PRESS(EDROW, "Save"));
        ok("Save shows the new text, still unlocked", cdp_wait_bool(c,
            "!" EDTA "&&!!" SECROW "&&" SECROW ".innerText.indexOf('wifi-Staff-2026\\nguest-Lobby-8')>=0", 9000) == 0);
        RUN("window.__k=null;fetch('/api/get?keys=wifi').then(function(r){return r.text()}).then(function(t){window.__k=t.trim()})");
        ok("the store holds one new locked value, never the text", cdp_wait_bool(c,
            "window.__k!==null&&/^\\d+\\|aisc:[^\\n]+$/.test(window.__k)&&window.__k.indexOf(window.__old)<0", 5000) == 0);
        RUN("window.__k=null;fetch('/api/reveal',{method:'POST',body:'pw123\\n'+" SECROW ".querySelector('.val').val}).then(function(r){return r.text()}).then(function(t){window.__k=t})");
        ok("and the same password opens it", cdp_wait_bool(c, "window.__k==='wifi-Staff-2026\\nguest-Lobby-8'", 9000) == 0);
        /* when it locks (GUI.md). The clocks are moved, never waited for;
         * HIDE stands in for a tab going to the background. */
#define SVAL "document.querySelector('.hit[data-id=\"'+window.__sid+'\"] .val')"
#define SOPEN "(!!opW&&" SVAL ".innerText.indexOf('guest-Lobby-8')>=0)"
#define SLOCKED "(opW===null&&!" SVAL ".open&&" SVAL ".innerText.indexOf('guest-Lobby')<0&&" SVAL ".innerText.indexOf('Unlock')>=0)"
#define UNLOCK "[].filter.call(" SVAL ".querySelectorAll('button'),function(b){return b.textContent==='Unlock'})[0].click();" \
               SVAL ".querySelector('input').value='pw123';[].filter.call(" SVAL ".querySelectorAll('button'),function(b){return b.textContent==='Unlock'})[0].click()"
#define HIDE(on) "Object.defineProperty(document,'hidden',{value:" on ",configurable:true});document.dispatchEvent(new Event('visibilitychange'))"
        RUN("window.__sid=opW.parentNode.dataset.id;opT=Date.now()-299000;opTick()");
        ok("untouched under 5 minutes it stays open", truthy(c, SOPEN));
        RUN("opT=Date.now()-300000;opTick()");
        ok("from 5 minutes it is locked, text and password gone", truthy(c, SLOCKED));
        RUN(UNLOCK); cdp_wait_bool(c, SOPEN, 9000);
        RUN(HIDE("true") ";opHid-=119000;" HIDE("false"));
        ok("back from another tab under 2 minutes it is open", truthy(c, SOPEN));
        RUN(HIDE("true") ";opHid-=120000;" HIDE("false"));
        ok("from 2 minutes it is locked", truthy(c, SLOCKED));
        /* unsaved changes: hidden, not lost, and no password held */
        RUN(UNLOCK); cdp_wait_bool(c, SOPEN, 9000);
        RUN("editVal(" SVAL ")"); cdp_wait_bool(c, "!!" EDTA, 3000);
        ok("a locked note's editor has no spelling check", truthy(c, EDTA ".spellcheck===false"));
        RUN(EDTA ".value='guest-Lobby-8 DRAFT';opT=Date.now()-300000;opTick()");
        ok("a time limit hides unsaved changes and says they are kept", truthy(c,
            SLOCKED "&&" SVAL ".innerText.indexOf('locked, unsaved changes kept')>=0&&edOpen.pp===null&&edOpen.t===null&&!" EDTA));
        RUN("setView('timeline')");
        ok("a refresh of the view waits for them", truthy(c, "rfW===true&&" SLOCKED));
        RUN("rfW=false;window.__q=null;window.confirm=function(m){window.__q=m;return false};setView('tags')");
        ok("another view asks before it drops them", truthy(c, "window.__q==='Discard your changes?'&&view!=='tags'&&edOpen.hid===true"));
        RUN(UNLOCK);
        ok("Unlock puts the editor back with them", cdp_wait_bool(c, "!!" EDTA "&&" EDTA ".value==='guest-Lobby-8 DRAFT'&&edOpen.pp==='pw123'", 9000) == 0);
        RUN("window.__q=null;window.confirm=function(m){window.__q=m;return true};" PRESS(EDROW, "Cancel"));
        ok("and Cancel, once it has asked, returns to the stored text", truthy(c,
            "window.__q==='Discard your changes?'&&" SOPEN "&&" SVAL ".innerText.indexOf('DRAFT')<0"));
        /* leaving it */
        RUN("editVal(" ROWOF("line 2 EDITED") ".querySelector('.val'))");
        ok("editing another note locks it", cdp_wait_bool(c, "!!" EDTA "&&" SLOCKED, 3000) == 0);
        RUN(PRESS(EDROW, "Cancel"));
        RUN(UNLOCK ";[].filter.call(" SVAL ".querySelectorAll('button'),function(b){return b.textContent==='Cancel'})[0].click();"
            "window.__k=null;fetch('/api/reveal',{method:'POST',body:'pw123\\n'+" SVAL ".val}).then(function(){setTimeout(function(){window.__k=1},300)})");
        ok("cancel while Unlock is working leaves it locked", cdp_wait_bool(c, "window.__k===1", 9000) == 0 && truthy(c, SLOCKED));
        RUN(UNLOCK); cdp_wait_bool(c, SOPEN, 9000);
        RUN("delRec(window.__sid)");
        ok("deleting it locks it at once", truthy(c, SLOCKED));
        RUN("document.getElementById('toastundo').click()");
        RUN(UNLOCK); ok("Undo returns it, locked, and it opens again", cdp_wait_bool(c, SOPEN, 9000) == 0);
        /* a menu left open when the note locks must not edit the ciphertext */
        RUN(SVAL ".parentNode.querySelector('.act .actbtn').click()");
        ok("the open menu offers edit text", truthy(c, "!" SVAL ".parentNode.querySelector('.actmenu').hidden"));
        RUN("opT=Date.now()-300000;opTick()");
        ok("locking closes the menu", truthy(c, SLOCKED "&&" SVAL ".parentNode.querySelector('.actmenu').hidden"));
        RUN("editVal(" SVAL ")");
        ok("and a locked note does not open in the editor", truthy(c, "!edOpen&&!" EDTA "&&" SLOCKED));
        /* a sync's reload waits for an open note, and for a password being typed */
        RUN(UNLOCK); cdp_wait_bool(c, SOPEN, 9000);
        RUN("window.__g=0;window.__sv=setView;setView=function(v){window.__g++;return window.__sv(v)};refresh()");
        ok("a sync's reload leaves an open note open", truthy(c, SOPEN "&&window.__g===0"));
        RUN("opT=Date.now()-300000;opTick()");
        ok("and runs once it locks", truthy(c, "opW===null&&window.__g===1&&rfW===false"));
        cdp_wait_bool(c, "!!" SVAL, 5000);
        RUN("[].filter.call(" SVAL ".querySelectorAll('button'),function(b){return b.textContent==='Unlock'})[0].click();" SVAL ".querySelector('input').value='pw';refresh()");
        ok("nor does it take a password being typed", truthy(c, "window.__g===1&&" SVAL ".querySelector('input').value==='pw'"));
        RUN("[].filter.call(" SVAL ".querySelectorAll('button'),function(b){return b.textContent==='Cancel'})[0].click();setView=window.__sv");
        ok("cancel lets it run", truthy(c, "window.__g===2"));
        cdp_wait_bool(c, "!!" SVAL, 5000);
        /* the password field: its refusals, its limit, and AIS stopped */
#define PRESSU "[].filter.call(" SVAL ".querySelectorAll('button'),function(b){return b.textContent==='Unlock'})[0].click()"
#define ERR SVAL ".querySelector('.err')"
        RUN(PRESSU); RUN(PRESSU);
        ok("Unlock with nothing typed says so", truthy(c, "!" ERR ".hidden&&" ERR ".textContent==='Type the password first.'"));
        RUN("window.__f=window.fetch;window.fetch=function(){return Promise.reject(new Error('down'))};" SVAL ".querySelector('input').value='pw123';" PRESSU);
        ok("Unlock with AIS stopped says so, the password kept", cdp_wait_bool(c, "!" ERR ".hidden&&/^Couldn't reach AIS/.test(" ERR ".textContent)&&" SVAL ".querySelector('input').value==='pw123'", 3000) == 0);
        RUN("window.__a=null;window.alert=function(m){window.__a=m};delRec(window.__sid);delFlush()");
        ok("a delete AIS never got says so and returns the row", cdp_wait_bool(c, "/^Couldn't reach AIS/.test(window.__a||'')&&" SVAL ".parentNode.style.display===''", 3000) == 0);
        RUN("window.fetch=window.__f");
        cdp_wait_bool(c, "!!" SVAL, 3000);
        RUN("if(!" SVAL ".querySelector('input'))" PRESSU ";" SVAL ".querySelector('input').value='typed';opT=Date.now()-300000;opTick()");
        ok("the time limit takes a typed password off the screen", truthy(c, "!" SVAL ".querySelector('input')&&" SLOCKED));
        /* tags saved on an unlocked note leave it unlocked, its tag line current */
        RUN(UNLOCK); cdp_wait_bool(c, SOPEN, 9000);
        RUN("window.__k=null;openEdit(window.__sid).then(function(){window.__k=1})"); cdp_wait_bool(c, "window.__k===1", 3000);
        RUN("window.__k=null;document.getElementById('edtag').value='edtagged';edSave().then(function(){window.__k=1})");
        ok("saving its tags leaves it unlocked", cdp_wait_bool(c, "window.__k===1", 5000) == 0 && truthy(c, SOPEN));
        ok("and its tag line shows them", truthy(c, "/edtagged/.test((" SVAL ".parentNode.querySelector('.meta')||{textContent:''}).textContent)"));
        RUN("opT=Date.now()-300000;opTick()"); cdp_wait_bool(c, "!rfW&&!!" SVAL, 5000);
        /* a save in progress ends first: nothing asks, nothing drops the editor */
        RUN(UNLOCK); cdp_wait_bool(c, SOPEN, 9000);
        RUN("editVal(" SVAL ")"); cdp_wait_bool(c, "!!" EDTA, 3000);
        RUN("window.__q=null;window.confirm=function(m){window.__q=m;return true};" EDTA ".value='guest-Lobby-8 again';" PRESS(EDROW, "Save") ";setView('tags')");
        ok("leaving during a save waits for it, unasked", truthy(c, "window.__q===null&&view!=='tags'&&!!edOpen&&edOpen.sav===true"));
        ok("Save says it is saving", truthy(c, "/^Cancel,Saving/.test([].map.call(edOpen.b.children,function(b){return b.disabled?b.textContent:''}).join())"));
        ok("and the save is shown", cdp_wait_bool(c, "!edOpen&&" SVAL ".innerText.indexOf('guest-Lobby-8 again')>=0", 9000) == 0);
        /* a due note has a row in Due and one in the list */
        RUN("window.__k=null;fetch('/api/put?keys=due:2020-01-02%20twice',{method:'POST',body:'shown twice'}).then(function(){window.__k=1})");
        cdp_wait_bool(c, "window.__k===1", 5000);
        RUN("setView('timeline')");
#define TWO "document.querySelectorAll('.hit[data-id=\"'+window.__two+'\"]')"
        cdp_wait_bool(c, "!!document.querySelector('#due .hit')&&document.querySelectorAll('.daygroup').length>1", 5000);
        RUN("window.__two=[].filter.call(document.querySelectorAll('#due .hit'),function(r){return r.innerText.indexOf('shown twice')>=0})[0].dataset.id");
        ok("a due note is shown twice", truthy(c, TWO ".length===2"));
        RUN("window.__q=null;window.confirm=function(m){window.__q=m;return false};editVal(" TWO "[0].querySelector('.val'))");
        cdp_wait_bool(c, "!!" EDTA, 3000);
        RUN(EDTA ".value+=' changed';delRec(window.__two)");
        ok("deleting it from one row asks about the changes in the other", truthy(c, "window.__q==='Discard your changes?'&&" TWO "[0].style.display===''&&!!" EDTA));
        RUN("window.__q=null;dueDone(window.__two,['due:2020-01-02'])");
        ok("so does Done", truthy(c, "window.__q==='Discard your changes?'&&" TWO "[0].style.display===''&&!!" EDTA));
        RUN("window.confirm=function(){return true};" PRESS(EDROW, "Cancel") ";delRec(window.__two)");
        ok("a delete hides both rows", truthy(c, TWO "[0].style.display==='none'&&" TWO "[1].style.display==='none'"));
        RUN("document.getElementById('toastundo').click()");
        ok("and Undo returns both", truthy(c, TWO "[0].style.display===''&&" TWO "[1].style.display===''"));
        RUN("window.__k=null;fetch('/api/del?id='+window.__two,{method:'POST'}).then(function(){window.__k=1})");
        cdp_wait_bool(c, "window.__k===1", 5000);
        RUN("setView('timeline')"); cdp_wait_bool(c, "!!" SVAL, 5000);
        RUN("window.__w=" SVAL ";" UNLOCK); cdp_wait_bool(c, "!!opW", 9000);
        RUN("window.__w=opW");
        cdp_eval_bool(c, "(function(){setView('timeline');return true})()", &(int){0});
        ok("another view locks it at once", truthy(c, "opW===null&&!window.__w.open"));
        cdp_wait_bool(c, "document.getElementById('out').innerText.indexOf('Unlock')>=0", 3000);
        cdp_eval_bool(c, "(function(){var b=[].slice.call(document.querySelectorAll('#out .hit button')).filter(function(b){return b.textContent==='Unlock'})[0];b.click();"
                         "var x=[].slice.call(document.querySelectorAll('#out .hit button')).filter(function(b){return b.textContent==='Cancel'})[0];x.click();return true})()", &(int){0});
        ok("a locked note's menu has neither copy nor edit text", truthy(c, "/^edit tags,/.test(" MENU(ROWOF("locked")) ")"));
        ok("Unlock then cancel leaves one lock and one menu", cdp_wait_bool(c,
            "(function(){var h=[].slice.call(document.querySelectorAll('#out .hit')).filter(function(r){return r.innerText.indexOf('locked')>=0})[0];"
            "return !!h&&h.querySelectorAll('.act').length===1&&(h.innerText.match(/locked/g)||[]).length===1})()", 3000) == 0);

        /* ---- saving an encrypted record ---------------------------------
         * The refusal first: a ticked Encrypt with no passphrase must NOT fall
         * back to saving in the clear. alert() is stubbed so the modal cannot
         * block the driver, and so its wording can be asserted. */
        cdp_eval_bool(c, "(function(){window.__alert=null;window.alert=function(m){window.__alert=m};"
                         "openSheet();document.getElementById('v').value='safe-combo-1234';"
                         "document.getElementById('vk').value='locker';"
                         "var e=document.getElementById('enc');e.checked=true;"
                         "e.dispatchEvent(new Event('change'));"
                         "document.getElementById('save').click();return true})()", &(int){0});
        ok("the lock switch shows the password field", cdp_wait_bool(c,
            "document.getElementById('pp').hidden===false", 3000) == 0);
        ok("and its confirmation field", cdp_wait_bool(c,
            "document.getElementById('pp2').hidden===false", 3000) == 0);
        /* Show reveals BOTH fields (one state, as the app's eyes), Hide masks
         * them again, and the next sheet starts masked. */
        ok("each field offers Show", truthy(c,
            "document.querySelectorAll('#sheet .eye').length===2"
            "&&document.querySelector('#sheet .eye').textContent==='Show'"));
        cdp_eval_bool(c, "(function(){document.querySelector('#sheet .eye').click();return true})()", &(int){0});
        ok("Show reveals both passwords", cdp_wait_bool(c,
            "document.getElementById('pp').type==='text'&&document.getElementById('pp2').type==='text'"
            "&&document.querySelectorAll('#sheet .eye')[1].textContent==='Hide'", 3000) == 0);
        cdp_eval_bool(c, "(function(){document.querySelectorAll('#sheet .eye')[1].click();return true})()", &(int){0});
        ok("Hide masks them again", cdp_wait_bool(c,
            "document.getElementById('pp').type==='password'&&document.getElementById('pp2').type==='password'", 3000) == 0);
        cdp_eval_bool(c, "(function(){document.querySelector('#sheet .eye').click();openSheet();return true})()", &(int){0});
        ok("a new sheet starts masked", cdp_wait_bool(c,
            "document.getElementById('pp').type==='password'&&document.querySelector('#sheet .eye').textContent==='Show'", 3000) == 0);
        /* back to the state the refusals below expect: lock on, no password yet */
        cdp_eval_bool(c, "(function(){document.getElementById('v').value='safe-combo-1234';"
                         "document.getElementById('vk').value='locker';"
                         "var e=document.getElementById('enc');e.checked=true;e.dispatchEvent(new Event('change'));"
                         "window.__alert=null;document.getElementById('save').click();return true})()", &(int){0});
        ok("and says a forgotten password loses the note", cdp_wait_bool(c,
            "document.getElementById('ppnote').hidden===false"
            "&&document.getElementById('ppnote').textContent==='Forget this password and the note is gone for good.'",
            3000) == 0);
        ok("no password is refused, in those words", cdp_wait_bool(c,
            "window.__alert==='Enter a password to lock it.'", 3000) == 0);
        ok("the sheet stays open to retry", cdp_wait_bool(c,
            "document.getElementById('sheet').hidden===false", 3000) == 0);
        ok("and nothing was saved in the clear",
           cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=locker')"
                            ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                         &(int){0}) == 0 &&
           cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('safe-combo-1234')<0", 5000) == 0);

        /* Mismatch blocks the save. The second value differs by a trailing
         * space only: the comparison must be exact, no trimming, because the
         * engine would encrypt under whatever #pp holds. */
        cdp_eval_bool(c, "(function(){window.__alert=null;"
                         "document.getElementById('pp').value='pw123';"
                         "document.getElementById('pp2').value='pw123 ';"
                         "document.getElementById('save').click();return true})()", &(int){0});
        ok("mismatched passwords are refused, in those words", cdp_wait_bool(c,
            "window.__alert==='The passwords don\\'t match.'", 3000) == 0);
        ok("the mismatch keeps the sheet open", cdp_wait_bool(c,
            "document.getElementById('sheet').hidden===false", 3000) == 0);
        ok("and saved nothing",
           cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=locker')"
                            ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                         &(int){0}) == 0 &&
           cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('safe-combo-1234')<0"
                            "&&window.__k.indexOf('aisc:')<0", 5000) == 0);

        /* Over the inline cap (AIS_SECRET_INLINE_MAX, 6000 bytes) the page
         * refuses BEFORE sending, in the app's sentence, and keeps the sheet.
         * A 12 KB note once drew "check AIS is still running" from a server
         * that was up, and a plain save of the same text works. */
        cdp_eval_bool(c, "(function(){window.__alert=null;"
                         "document.getElementById('pp2').value='pw123';"
                         "document.getElementById('v').value=new Array(6002).join('s');"
                         "document.getElementById('save').click();return true})()", &(int){0});
        ok("a locked note over 6000 characters is refused, in those words", cdp_wait_bool(c,
            "window.__alert==='A locked note holds about 6000 letters, fewer in other "
            "alphabets. Split it, or save it without a password.'", 3000) == 0);
        ok("the over-long note keeps the sheet open", cdp_wait_bool(c,
            "document.getElementById('sheet').hidden===false", 3000) == 0);
        /* a tag over 255 BYTES is refused the same way (the engine's unit is the
         * byte: 100 Cyrillic letters are 200 bytes, 130 are 260) */
        cdp_eval_bool(c, "(function(){window.__alert=null;"
                         "document.getElementById('v').value='safe-combo-1234';"
                         "document.getElementById('vk').value='locker '+new Array(131).join('\u0436');"
                         "document.getElementById('save').click();return true})()", &(int){0});
        ok("a tag over 255 bytes is refused, in those words", cdp_wait_bool(c,
            "window.__alert==='One of your tags is too long (max 255 letters, fewer in other alphabets).'", 3000) == 0);
        ok("and saved nothing",
           cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=locker')"
                            ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                         &(int){0}) == 0 &&
           cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('aisc:')<0", 5000) == 0);

        /* A server refusal (413) reaches the user in the server's own sentence:
         * a plain note past the request buffer. The pre-checks let it through,
         * and the alert must not blame a dead server. */
        cdp_eval_bool(c, "(function(){window.__alert=null;"
                         "document.getElementById('vk').value='locker';"
                         "document.getElementById('enc').checked=false;"
                         "document.getElementById('v').value=new Array(70001).join('p');"
                         "document.getElementById('save').click();return true})()", &(int){0});
        ok("a plain note over 64 KB shows the server's own sentence", cdp_wait_bool(c,
            "window.__alert==='This note is too long to save here (over 64 KB). "
            "Split it into two notes.'", 5000) == 0);
        ok("and keeps the sheet open", cdp_wait_bool(c,
            "document.getElementById('sheet').hidden===false", 3000) == 0);

        cdp_eval_bool(c, "(function(){document.getElementById('v').value='safe-combo-1234';"
                         "document.getElementById('enc').checked=true;"
                         "document.getElementById('save').click();return true})()", &(int){0});
        ok("matching passwords save and close", cdp_wait_bool(c,
            "document.getElementById('sheet').hidden===true", 5000) == 0);
        /* what landed is the marker, not the value: the whole point of the box */
        ok("the stored value is encrypted, not the cleartext",
           cdp_eval_bool(c, "(function(){window.__k=null;fetch('/api/get?keys=locker')"
                            ".then(function(r){return r.text()}).then(function(t){window.__k=t});return true})()",
                         &(int){0}) == 0 &&
           cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('aisc:')>=0"
                            "&&window.__k.indexOf('safe-combo-1234')<0", 5000) == 0);
    }

    /* ---- value-ranked search + tag autocomplete -------------------------
     * The search's second half: records whose VALUE holds the query rank
     * after the tag matches, under one "Found in the text" separator,
     * deduped by id, and the value match is case-insensitive end to end.
     * Seed three records over the API: one findable only by a value word,
     * one matching a query both ways, one matching that query by value only. */
    cdp_eval_bool(c, "(function(){window.__f1=null;fetch('/api/put?keys=contacts',"
                     "{method:'POST',body:'call the plumber Mario'})"
                     ".then(function(r){return r.text()}).then(function(t){window.__f1=t});return true})()",
                  &(int){0});
    cdp_wait_bool(c, "window.__f1!==null", 5000);
    cdp_eval_bool(c, "(function(){window.__f2=null;fetch('/api/put?keys=gelato',"
                     "{method:'POST',body:'gelato place in dorsoduro'})"
                     ".then(function(r){return r.text()}).then(function(t){window.__f2=t});return true})()",
                  &(int){0});
    cdp_wait_bool(c, "window.__f2!==null", 5000);
    cdp_eval_bool(c, "(function(){window.__f3=null;fetch('/api/put?keys=food',"
                     "{method:'POST',body:'best gelato in rome'})"
                     ".then(function(r){return r.text()}).then(function(t){window.__f3=t});return true})()",
                  &(int){0});
    cdp_wait_bool(c, "window.__f3!==null", 5000);

    /* (a) a word that is in the value but in NO tag still finds the record,
     * listed after the separator; nothing sits before the separator */
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='plumber';"
                     "setView('recall');return true})()", &(int){0});
    ok("a value-only word finds its record", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('plumber Mario')>=0", 5000) == 0);
    ok("it renders after the value separator", cdp_wait_bool(c,
        "!!document.getElementById('vsep')"
        "&&document.getElementById('out').innerText.indexOf('Found in the text')"
        "<document.getElementById('out').innerText.indexOf('plumber Mario')", 3000) == 0);
    ok("no tag matched, so no rows precede the separator", cdp_wait_bool(c,
        "document.getElementById('out').querySelectorAll('.hit').length===1", 3000) == 0);
    ok("the count line is the value half's", cdp_wait_bool(c,
        "document.getElementById('count').textContent.indexOf('1 result')>=0", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='PLUMBER';"
                     "setView('recall');return true})()", &(int){0});
    ok("and the value match is case-insensitive", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('plumber Mario')>=0", 5000) == 0);

    /* (b) a query matching both ways: the tag match stays before the
     * separator, the value-only record lands after it, and the record that
     * matched both ways is listed exactly once */
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='gelato';"
                     "setView('recall');return true})()", &(int){0});
    ok("the tag match renders before the separator", cdp_wait_bool(c,
        "(function(){var t=document.getElementById('out').innerText;"
        "return t.indexOf('dorsoduro')>=0&&t.indexOf('Found in the text')>t.indexOf('dorsoduro')})()",
        5000) == 0);
    ok("the value-only record renders after it", cdp_wait_bool(c,
        "(function(){var t=document.getElementById('out').innerText;"
        "return t.indexOf('best gelato in rome')>t.indexOf('Found in the text')})()", 3000) == 0);
    ok("the both-ways record is not duplicated", cdp_wait_bool(c,
        "document.getElementById('out').innerText.split('dorsoduro').length===2", 3000) == 0);
    ok("the count names both halves", cdp_wait_bool(c,
        "document.getElementById('count').textContent"
        ".indexOf('1 result + 1 in the text')>=0", 3000) == 0);
    cdp_eval_bool(c, "(function(){openSheet();return true})()", &(int){0});
    ok("a tag-matched prefill keeps focus on the value", cdp_wait_bool(c,
        "document.activeElement&&document.activeElement.id==='v'", 3000) == 0);
    cdp_eval_bool(c, "(function(){closeSheet();return true})()", &(int){0});

    /* (c) tag autocomplete under the search field: typing a prefix of an
     * existing tag offers a chip; tapping it completes the token (plus a
     * trailing space) and re-runs the search */
    cdp_eval_bool(c, "(function(){var q=document.getElementById('q');q.value='';q.focus();"
                     "return true})()", &(int){0});
    cdp_insert_text(c, "gela");
    ok("typing a prefix offers the tag chip", cdp_wait_bool(c,
        "(function(){var r=document.getElementById('qsuggest');"
        "for(var i=0;i<r.children.length;i++)if(r.children[i].textContent==='gelato')return true;"
        "return false})()", 5000) == 0);
    ok("tapping it completes the token and searches", cdp_eval_bool(c,
        "(function(){var r=document.getElementById('qsuggest');"
        "for(var i=0;i<r.children.length;i++)if(r.children[i].textContent==='gelato'){r.children[i].click();return true}"
        "return false})()", &(int){0}) == 0 &&
        cdp_wait_bool(c, "document.getElementById('q').value==='gelato '", 3000) == 0 &&
        cdp_wait_bool(c, "document.getElementById('out').innerText.indexOf('dorsoduro')>=0", 5000) == 0);
    /* the same row sits under the Add and Edit tag fields */
    ok("the Add sheet carries a suggestion row", cdp_wait_bool(c,
        "!!document.getElementById('vksuggest')", 3000) == 0);
    ok("the Edit sheet carries a suggestion row", cdp_wait_bool(c,
        "!!document.getElementById('edsuggest')", 3000) == 0);

    /* Import bookmarks: the Sync sheet's links button feeds a file to
     * /api/import-links; afterwards the page shows the batch under its marker
     * key. The file is built in the page (a File object) so no picker is
     * needed; alert() is stubbed, since a real one would block the protocol. */
    cdp_eval_bool(c, "(function(){openSync();return true})()", &(int){0});
    ok("the Sync sheet offers Import bookmarks", cdp_wait_bool(c,
        "(function(){var b=document.getElementById('linksbtn');"
        "return !!b&&b.textContent==='Import bookmarks'})()", 3000) == 0);
    ok("its file input takes csv and html", truthy(c,
        "(function(){var a=document.getElementById('filelinks').accept;"
        "return a.indexOf('.csv')>=0&&a.indexOf('.html')>=0})()"));
    cdp_eval_bool(c, "(function(){window.__msg=null;window.alert=function(m){window.__msg=m};"
        "var f=new File(['title,url,time_added,tags,status\\n"
        "Bread,https://bread.example/,1690000000,baking|rye,unread\\n'],'part_000000.csv');"
        "linksImport([f]);return true})()", &(int){0});
    ok("a Pocket csv imports and says so", cdp_wait_bool(c,
        "!!window.__msg&&window.__msg.indexOf('Imported 1 link under \\'pocket\\'')===0", 5000) == 0);
    ok("the page then shows the batch under its marker", cdp_wait_bool(c,
        "document.getElementById('q').value==='pocket'&&"
        "document.getElementById('out').innerText.indexOf('bread.example')>=0", 5000) == 0);
    ok("a file with no url column is refused by name", cdp_eval_bool(c,
        "(function(){window.__msg=null;var f=new File(['name,age\\nbob,3\\n'],'people.csv');"
        "linksImport([f]);return true})()", &(int){0}) == 0 &&
        cdp_wait_bool(c, "!!window.__msg&&window.__msg.indexOf('people.csv: no url column')>=0", 5000) == 0);

    /* ---- the Add sheet under a mouse ------------------------------------
     * Issue #3: on Windows, selecting text in a field closed the whole form.
     * A drag that starts in a field and ends on the dimmed backdrop makes the
     * browser fire the click on their common ancestor, the backdrop, and the
     * backdrop's click handler closed the sheet. The sheet may close only when
     * the press started on the backdrop too. Real mouse events, not .click(). */
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='';setView('timeline');openSheet();return true})()", &(int){0});
    ok("the Add sheet is open", cdp_wait_bool(c, "document.getElementById('sheet').hidden===false", 3000) == 0);
    int vx = 0, vy = 0;
    ok("the text field has a place on screen",
       cdp_eval_int(c, "Math.round(document.getElementById('v').getBoundingClientRect().left+20)", &vx) == 0 &&
       cdp_eval_int(c, "Math.round(document.getElementById('v').getBoundingClientRect().top+10)", &vy) == 0);
    ok("the corner of the page is the backdrop", truthy(c,
        "document.elementFromPoint(4,4)===document.getElementById('sheet')"));
    cdp_mouse(c, "mousePressed", vx, vy);
    cdp_mouse(c, "mouseMoved", 4, 4);
    cdp_mouse(c, "mouseReleased", 4, 4);
    ok("a drag-select from a field past the card keeps the sheet",
       cdp_wait_bool(c, "document.getElementById('sheet').hidden===false", 500) == 0);
    /* and a sheet with typed text closes only by Cancel or Save: a stray
     * click on the backdrop, or an Escape, must not throw the draft away */
    cdp_eval_bool(c, "(function(){document.getElementById('v').value='a draft';return true})()", &(int){0});
    cdp_mouse(c, "mousePressed", 4, 4);
    cdp_mouse(c, "mouseReleased", 4, 4);
    ok("a backdrop click keeps a sheet with typed text",
       cdp_wait_bool(c, "document.getElementById('sheet').hidden===false", 500) == 0);
    cdp_key(c, "Escape");
    ok("so does Escape", cdp_wait_bool(c, "document.getElementById('sheet').hidden===false", 500) == 0
       && truthy(c, "document.getElementById('v').value==='a draft'"));
    cdp_eval_bool(c, "(function(){document.getElementById('v').value='';return true})()", &(int){0});
    cdp_mouse(c, "mousePressed", 4, 4);
    cdp_mouse(c, "mouseReleased", 4, 4);
    ok("a click on the backdrop closes an untouched sheet", cdp_wait_bool(c, "document.getElementById('sheet').hidden===true", 3000) == 0);
    cdp_eval_bool(c, "(function(){openSheet();return true})()", &(int){0});
    cdp_key(c, "Escape");
    ok("so does Escape", cdp_wait_bool(c, "document.getElementById('sheet').hidden===true", 3000) == 0);
    /* the Edit sheet follows the same rule */
    cdp_eval_bool(c, "(function(){openEdit(2);return true})()", &(int){0});
    ok("the Edit sheet is open", cdp_wait_bool(c, "document.getElementById('editsheet').hidden===false&&edTags.length>0", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('edtag').value='x';return true})()", &(int){0});
    cdp_key(c, "Escape");
    ok("Escape keeps an edited tag list", cdp_wait_bool(c, "document.getElementById('editsheet').hidden===false", 500) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('edtag').value='';return true})()", &(int){0});
    cdp_key(c, "Escape");
    ok("and closes an unedited one", cdp_wait_bool(c, "document.getElementById('editsheet').hidden===true", 3000) == 0);

    /* Issue #2: a term left in the search box landed in the new item's tags.
     * Tags are typed fresh far more often than a searched tag is reused, so
     * the Add sheet opens with empty tags from every view. */
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='stale';setView('timeline');return true})()", &(int){0});
    cdp_wait_bool(c, HIT, 3000);
    cdp_eval_bool(c, "(function(){openSheet();return true})()", &(int){0});
    ok("Add from Recent leaves the tags empty", cdp_wait_bool(c,
        "document.getElementById('sheet').hidden===false&&document.getElementById('vk').value===''", 3000) == 0);
    ok("and lands on the text field", truthy(c, "document.activeElement===document.getElementById('v')"));
    cdp_eval_bool(c, "(function(){closeSheet();document.getElementById('q').value='venice';setView('recall');return true})()", &(int){0});
    cdp_wait_bool(c, HIT, 3000);
    cdp_eval_bool(c, "(function(){openSheet();return true})()", &(int){0});
    ok("Add from a search leaves the tags empty too", cdp_wait_bool(c,
        "document.getElementById('sheet').hidden===false&&document.getElementById('vk').value===''", 3000) == 0);
    cdp_eval_bool(c, "(function(){closeSheet();document.getElementById('q').value='';return true})()", &(int){0});

    /* The project chip (doc/dev/project-chip/SPEC.md): one tag the page keeps
     * active, chosen from the Tags view. Recent lists only its items, a search
     * is ANDed with it, the Add sheet starts with it, and it survives a reload. */
#define TAGROW(k) "[].slice.call(document.querySelectorAll('.tagrow')).filter(function(r){return r.querySelector('.taglink').textContent=='" k "'})[0]"
#define CANAL "document.getElementById('out').innerText.indexOf('example.org/gondola')>=0"
    /* two records under 'trip', one of them under 'venice' too (an earlier test
     * took 'trip' off the seeded record) */
    cdp_eval_bool(c, "(function(){window.__p=0;fetch('/api/put?keys='+encodeURIComponent('trip venice'),{method:'POST',body:'https://example.org/gondola'}).then(function(){"
                     "return fetch('/api/put?keys=trip',{method:'POST',body:'https://example.org/lagoon'})}).then(function(){window.__p=1});return true})()", &(int){0});
    ok("seed two records under 'trip'", cdp_wait_bool(c, "window.__p===1", 5000) == 0);
    cdp_eval_bool(c, "(function(){location.hash='#tags';setView('tags');return true})()", &(int){0});
    ok("tags view lists 'trip'", cdp_wait_bool(c, "!!" TAGROW("trip"), 5000) == 0);
    ok("no project yet: no chip, no row first", truthy(c,
        "proj===''&&document.getElementById('pchip').hidden&&!document.querySelector('.tagrow.proj')"));
    ok("the row menu offers 'Make it the project' first", truthy(c,
        TAGROW("trip") ".querySelector('.pop button').textContent==='Make it the project'"));
    cdp_eval_bool(c, "(function(){var r=" TAGROW("trip") ";r.querySelector('.tagmenu').click();r.querySelector('.projitem').click();return true})()", &(int){0});
    ok("choosing it shows the chip in the search bar", cdp_wait_bool(c,
        "proj==='trip'&&!document.getElementById('pchip').hidden&&document.getElementById('pname').textContent==='trip'", 3000) == 0);
    ok("the first project explains itself once", cdp_wait_bool(c,
        "!document.getElementById('toast').hidden&&document.getElementById('toast').innerText.indexOf('Working in trip on this device')>=0", 3000) == 0);
    ok("it is kept under the library path", truthy(c, "lib.length>0&&localStorage.getItem('ais.project:'+lib)==='trip'"));
    ok("the Tags view puts the project first, tinted", cdp_wait_bool(c,
        "document.querySelector('.tagrow').className.indexOf('proj')>=0&&document.querySelector('.tagrow .taglink').textContent==='trip'", 3000) == 0);
    ok("its menu now says 'Leave project'", truthy(c,
        "document.querySelector('.tagrow .pop button').textContent==='Leave project'"));
    ok("the search box asks for more tags", truthy(c, "document.getElementById('q').placeholder==='more tags'"));

    /* Recent inside the project: only its items, the project tag not repeated */
    cdp_eval_bool(c, "(function(){setView('timeline');return true})()", &(int){0});
    ok("Recent lists the project's item", cdp_wait_bool(c, CANAL, 5000) == 0);
    ok("and not the others", truthy(c, "!(" HIT ")"));
    ok("the row's tag line omits the project tag", truthy(c,
        "(function(){var m=[].slice.call(document.querySelectorAll('#out .hit')).filter(function(r){return r.innerText.indexOf('gondola')>=0})[0].querySelector('.meta').textContent;return m.indexOf('venice')>=0&&m.indexOf('trip')<0})()"));
    ok("Recent still has day headers", truthy(c, "!!document.querySelector('#out .daygroup')"));

    /* Search: the project ANDed with the typed tags, one-shot escape under the results */
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='venice';setView('recall');return true})()", &(int){0});
    ok("a search inside the project finds the item under both", cdp_wait_bool(c, CANAL, 5000) == 0);
    ok("and not the one under venice alone", truthy(c, "!(" HIT ")"));
    ok("the results say which project, with a way out", cdp_wait_bool(c,
        "!!document.getElementById('scope')&&document.getElementById('scope').textContent.indexOf('Only items tagged trip.')>=0", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.querySelector('#scope .link').click();return true})()", &(int){0});
    ok("'Search all items' runs the same search everywhere", cdp_wait_bool(c, HIT, 5000) == 0);
    ok("the chip stays", truthy(c, "proj==='trip'&&!document.getElementById('pchip').hidden"));
    cdp_eval_bool(c, "(function(){setView('recall');return true})()", &(int){0});
    ok("the next search is inside the project again", cdp_wait_bool(c, "!(" HIT ")&&" CANAL, 5000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('anyk').setAttribute('aria-pressed','true');document.getElementById('q').value='venice locker';setView('recall');return true})()", &(int){0});
    ok("'Any tag' ORs the typed tags, the project stays required", cdp_wait_bool(c, CANAL, 5000) == 0);
    ok("so an item outside the project is not listed", truthy(c, "!(" HIT ")&&document.getElementById('out').innerText.indexOf('wifi-Staff-2026')<0"));
    cdp_eval_bool(c, "(function(){document.getElementById('anyk').setAttribute('aria-pressed','false');document.getElementById('q').value='';setView('recall');return true})()", &(int){0});
    ok("the empty search names the project", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('Type tags to search inside trip.')>=0", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='nosuchtag';setView('recall');return true})()", &(int){0});
    ok("no match says so, inside the project", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('No results for nosuchtag in trip')>=0&&!!document.getElementById('scope')", 5000) == 0);

    /* The Add sheet: the chip is one of the tags; its cross leaves one item out */
    cdp_eval_bool(c, "(function(){openSheet();return true})()", &(int){0});
    ok("the Add sheet opens with the project chip", cdp_wait_bool(c,
        "!document.getElementById('sheet').hidden&&!document.getElementById('vkchip').hidden&&document.getElementById('vkname').textContent==='trip'", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('v').value='proj-item-1';document.getElementById('vk').value='alpha';save();return true})()", &(int){0});
    ok("a saved item shows in the project's Recent", cdp_wait_bool(c,
        "document.getElementById('sheet').hidden&&document.getElementById('out').innerText.indexOf('proj-item-1')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='alpha';setView('recall');return true})()", &(int){0});
    ok("it carries the project tag (found by project AND alpha)", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('proj-item-1')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){openSheet();document.getElementById('vkout').click();return true})()", &(int){0});
    ok("the sheet chip's cross hides it", cdp_wait_bool(c, "document.getElementById('vkchip').hidden&&vkOut", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('v').value='proj-item-2';document.getElementById('vk').value='beta';save();return true})()", &(int){0});
    ok("saving it says so", cdp_wait_bool(c,
        "document.getElementById('sheet').hidden&&!document.getElementById('toast').hidden&&document.getElementById('toast').innerText.indexOf('Saved outside trip')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){setView('timeline');return true})()", &(int){0});
    ok("the item saved outside the project is not in its Recent", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('proj-item-1')>=0&&document.getElementById('out').innerText.indexOf('proj-item-2')<0", 5000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='beta';setView('recall');return true})()", &(int){0});
    ok("a search inside the project does not find it", cdp_wait_bool(c,
        "document.getElementById('out').innerText.indexOf('No results for beta in trip')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){document.querySelector('#scope .link').click();return true})()", &(int){0});
    ok("'Search all items' does", cdp_wait_bool(c, "document.getElementById('out').innerText.indexOf('proj-item-2')>=0", 5000) == 0);
    cdp_eval_bool(c, "(function(){openSheet();return true})()", &(int){0});
    ok("the chip is back on the next Add", cdp_wait_bool(c, "!document.getElementById('vkchip').hidden&&!vkOut", 3000) == 0);
    /* what the page sends: the server lists a doubled tag once */
    RUN("window.__pf=window.fetch;window.__k='';window.fetch=function(u,o){var m=/\\/api\\/put\\?keys=([^&]*)/.exec(''+u);"
        "if(m)window.__k=decodeURIComponent(m[1]);return window.__pf.call(window,u,o)}");
    cdp_eval_bool(c, "(function(){document.getElementById('v').value='proj-item-3';document.getElementById('vk').value='Trip gamma';save();return true})()", &(int){0});
    ok("saved with the project typed by hand", cdp_wait_bool(c,
        "document.getElementById('sheet').hidden&&document.getElementById('out').innerText.indexOf('proj-item-3')>=0", 5000) == 0);
    ok("it carries the project tag once", cdp_wait_bool(c, "window.__k==='Trip gamma'", 5000) == 0);
    RUN("window.fetch=window.__pf");

    /* Leaving: the cross, the chip's menu, Backspace twice; each undoable */
    cdp_eval_bool(c, "(function(){document.getElementById('pleave').click();return true})()", &(int){0});
    ok("the bar chip's cross leaves the project", cdp_wait_bool(c,
        "proj===''&&document.getElementById('pchip').hidden&&localStorage.getItem('ais.project:'+lib)===null", 3000) == 0);
    ok("with Undo", cdp_wait_bool(c,
        "!document.getElementById('toast').hidden&&document.getElementById('toast').innerText.indexOf('Left trip')>=0&&!document.getElementById('toastundo').hidden", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('toastundo').click();return true})()", &(int){0});
    ok("Undo brings it back", cdp_wait_bool(c, "proj==='trip'&&!document.getElementById('pchip').hidden&&document.getElementById('toast').hidden", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('pname').click();return true})()", &(int){0});
    ok("tapping the name opens the chip menu", cdp_wait_bool(c, "!document.getElementById('pmenu').hidden", 3000) == 0);
    ok("which says the project is kept on this device", truthy(c, "document.getElementById('pmenu').textContent.indexOf('Kept on this device')>=0"));
    cdp_eval_bool(c, "(function(){document.getElementById('pswitch').click();return true})()", &(int){0});
    ok("'Switch project' opens the Tags view", cdp_wait_bool(c, "view==='tags'&&document.getElementById('pmenu').hidden", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('pname').click();document.getElementById('pleave2').click();return true})()", &(int){0});
    ok("'Leave project' leaves it", cdp_wait_bool(c, "proj===''&&document.getElementById('pchip').hidden", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('toastundo').click();return true})()", &(int){0});
    ok("undone again", cdp_wait_bool(c, "proj==='trip'", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('q').value='';document.getElementById('q').focus();return true})()", &(int){0});
    cdp_key(c, "Backspace");
    ok("Backspace in the empty box selects the chip", cdp_wait_bool(c, "document.getElementById('pchip').classList.contains('sel')&&proj==='trip'", 3000) == 0);
    cdp_key(c, "Backspace");
    ok("a second Backspace removes it", cdp_wait_bool(c, "proj===''&&document.getElementById('pchip').hidden", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('toastundo').click();return true})()", &(int){0});
    ok("undone once more", cdp_wait_bool(c, "proj==='trip'", 3000) == 0);

    /* Persistence: a reload keeps the project and opens on its Recent */
    cdp_eval_bool(c, "(function(){location.hash='';return true})()", &(int){0});
    /* as a release up to 0.3.48 kept it after a rename to "Trip" */
    cdp_eval_bool(c, "(function(){localStorage.setItem('ais.project:'+lib,'Trip');return true})()", &(int){0});
    ok("reload", cdp_navigate(c, url) == 0);
    ok("the project survives a reload", cdp_wait_bool(c, "typeof proj!=='undefined'&&proj==='trip'&&!document.getElementById('pchip').hidden", 5000) == 0);
    ok("and Recent opens inside it", cdp_wait_bool(c, CANAL "&&!(" HIT ")", 5000) == 0);

    /* Removing the tag from every item ends the project with it */
    cdp_eval_bool(c, "(function(){location.hash='#tags';setView('tags');return true})()", &(int){0});
    cdp_wait_bool(c, "!!" TAGROW("trip"), 5000);
    cdp_eval_bool(c, "(function(){untagKey('trip');delFlush();return true})()", &(int){0});
    ok("removing the project's tag ends the project", cdp_wait_bool(c,
        "proj===''&&document.getElementById('pchip').hidden&&localStorage.getItem('ais.project:'+lib)===null", 5000) == 0);
    cdp_eval_bool(c, "(function(){setView('timeline');return true})()", &(int){0});
    ok("Recent is the whole library again", cdp_wait_bool(c, HIT "&&document.getElementById('out').innerText.indexOf('proj-item-2')>=0", 5000) == 0);

    /* joining an address outside the private networks: the server answers
     * "not local", the page asks, and a Cancel sends nothing further (confirm()
     * is stubbed, since a real one would block the protocol) */
    cdp_eval_bool(c, "(function(){window.__far='';window.confirm=function(m){window.__far=m;return false};"
        "openSync();syncJoinPane();document.getElementById('jaddr').value='http://203.0.113.5:8766';"
        "document.getElementById('jtok').value='abc';syncJoinGo();return true})()", &(int){0});
    ok("a join outside the private networks asks first", cdp_wait_bool(c,
        "window.__far.indexOf('203.0.113.5')>=0&&window.__far.indexOf('Sync anyway?')>0"
        "&&document.getElementById('joinstatus').textContent===''", 5000) == 0);
    cdp_eval_bool(c, "(function(){closeSync();return true})()", &(int){0});

    /* --- Get AIS: a device without AIS gets the download page as a code. No
     * sync starts, and the sheet opened again is the ordinary one. */
    cdp_eval_bool(c, "(function(){openSync();document.getElementById('getbtn').click();return true})()", &(int){0});
    ok("Get AIS on the other device draws the download link, and hosts nothing", cdp_wait_bool(c,
        "(function(){var g=document.getElementById('getais'),a=document.getElementById('getlink');"
        "return !g.hidden&&g.offsetParent!==null&&!!document.querySelector('#getqr canvas')"
        "&&a.href==='https://github.com/Anode1/ais#download'&&a.textContent===a.href"
        "&&document.getElementById('synctitle').textContent==='Get AIS on the other device'"
        "&&document.getElementById('synchost').hidden&&hostUrl===''"
        "&&document.getElementById('syncpick').style.display==='none'})()", 3000) == 0);
    cdp_eval_bool(c, "(function(){closeSync();openSync();return true})()", &(int){0});
    ok("and the sheet opened again is the ordinary one", cdp_wait_bool(c,
        "document.getElementById('getais').hidden&&document.getElementById('syncpick').style.display==='flex'"
        "&&document.getElementById('synctitle').textContent==='Sync & backup'", 3000) == 0);
    cdp_eval_bool(c, "(function(){closeSync();return true})()", &(int){0});

    /* --- tag sync: one tag's items over the same Host / Join ---------------
     * The row and the pane; a tag no sync takes is refused with its sentence;
     * the host says what leaves before it shows a code; the code names the tag
     * and its link is ais://tag; and a peer joining with that tag (this same
     * server, over the API) ends the round with the counts on screen. confirm()
     * is stubbed: a real one would block the protocol. */
    cdp_eval_bool(c, "(function(){window.__ask=[];window.confirm=function(m){window.__ask.push(m);return true};"
        "openSync();return true})()", &(int){0});
    ok("the Sync sheet offers Sync one tag, under the two whole-index buttons", cdp_wait_bool(c,
        "(function(){var b=document.getElementById('synctagbtn'),h=document.getElementById('synchostbtn');"
        "return !!b&&b.textContent==='Sync one tag'&&b.offsetParent!==null"
        "&&(h.compareDocumentPosition(b)&Node.DOCUMENT_POSITION_FOLLOWING)!==0})()", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('synctagbtn').click();"
        "document.getElementById('stag').value='two words';document.getElementById('staghost').click();return true})()", &(int){0});
    ok("a tag no sync takes is refused with its sentence", cdp_wait_bool(c,
        "document.getElementById('stagmsg').textContent==='One tag of at most 255 bytes: no space, comma or |, no leading -, and not a due: tag.'"
        "&&document.getElementById('synchost').hidden&&window.__ask.length===0", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('stag').value='due:2028-11';"
        "document.getElementById('stagjoin').click();return true})()", &(int){0});
    ok("and a due tag likewise, for a join", cdp_wait_bool(c,
        "document.getElementById('stagmsg').textContent.indexOf('not a due: tag')>0"
        "&&document.getElementById('syncjoin').hidden", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('stag').value='venice';"
        "document.getElementById('staghost').click();return true})()", &(int){0});
    ok("the host says what leaves this device before it shows a code", cdp_wait_bool(c,
        "window.__ask.length===1&&window.__ask[0].indexOf('Sync venice?')===0"
        "&&window.__ask[0].indexOf('items tagged venice go to the other device')>0"
        "&&window.__ask[0].indexOf('They arrive tagged venice only; other tags stay where they are.')>0"
        "&&window.__ask[0].indexOf('Nothing is deleted on either device.')>0"
        "&&window.__ask[0].indexOf('an item crossed off here later is not removed there')>0", 5000) == 0);
    ok("the code names the tag and its link is ais://tag", cdp_wait_bool(c,
        "document.getElementById('hosttag').textContent==='tag: venice'"
        "&&document.getElementById('synctitle').textContent==='Sync venice'"
        "&&document.getElementById('hostintro').textContent.indexOf('choose Sync one tag, type venice, then Type the code')>0"
        "&&document.getElementById('hosttagline').textContent==='Only the items tagged venice. Nothing is deleted.'"
        "&&hostUrl!==''&&hostLink(hostUrl,hostTok,hostTag).indexOf('ais://tag?host=')===0"
        "&&hostLink(hostUrl,hostTok,hostTag).indexOf('&tag=venice')>0"
        "&&hostLink(hostUrl,hostTok,'').indexOf('ais://sync?host=')===0", 8000) == 0);
    cdp_eval_bool(c, "(function(){fetch('/api/sync/join?tag=venice',{method:'POST',"
        "body:'http://127.0.0.1:'+hostUrl.split(':').pop()+'\\n'+hostTok});return true})()", &(int){0});
    ok("a peer joining with the tag ends the round with the counts", cdp_wait_bool(c,
        "/^Synced venice\\. \\d+ arrived, \\d+ sent\\. Nothing was deleted\\.$/"
        ".test(document.getElementById('hoststatus').textContent)", 12000) == 0);
    /* the joiner's side: its pane is titled for the tag, and it asks before connecting */
    cdp_eval_bool(c, "(function(){window.__ask=[];window.confirm=function(m){window.__ask.push(m);return false};"
        "openTagSync('venice');document.getElementById('stagjoin').click();return true})()", &(int){0});
    ok("the join pane is titled for the tag", cdp_wait_bool(c,
        "document.getElementById('jointagline').textContent==='Type the code for venice'"
        "&&document.getElementById('joinhelp').textContent.indexOf('choose Sync one tag, type venice and Show a code')>0"
        "&&!document.getElementById('syncjoin').hidden", 5000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('jaddr').value='http://192.168.1.5:8766';"
        "document.getElementById('jtok').value='abc';syncJoinGo();return true})()", &(int){0});
    ok("the joiner is told what goes, and a Cancel connects to nothing", cdp_wait_bool(c,
        "window.__ask.length===1&&window.__ask[0].indexOf('Sync one tag?')===0"
        "&&window.__ask[0].indexOf('You typed the tag venice; the other device (192.168.1.5:8766) must show the same tag.')>0"
        "&&window.__ask[0].indexOf('tagged venice go there')>0"
        "&&document.getElementById('joinstatus').textContent===''", 5000) == 0);
    /* an address off the network: that question comes first, and a Cancel
     * there means the tag question is never asked */
    cdp_eval_bool(c, "(function(){window.__ask=[];document.getElementById('jaddr').value='http://203.0.113.5:8766';"
        "syncJoinGo();return true})()", &(int){0});
    ok("off the network, that question comes before the tag's", cdp_wait_bool(c,
        "window.__ask.length===1&&window.__ask[0].indexOf('203.0.113.5')>=0"
        "&&window.__ask[0].indexOf('Syncing sends your items tagged venice to that computer')>0", 5000) == 0);
    /* opening Sync the ordinary way is the whole index again */
    cdp_eval_bool(c, "(function(){closeSync();openSync();return true})()", &(int){0});
    ok("the ordinary Sync sheet carries no tag over", cdp_wait_bool(c,
        "syncTag===''&&document.getElementById('synctag').hidden&&document.getElementById('hosttagline').hidden"
        "&&document.getElementById('synctitle').textContent==='Sync & backup'"
        "&&document.getElementById('hostintro').textContent.indexOf('choose Scan or type a code')>0", 3000) == 0);
    cdp_eval_bool(c, "(function(){document.getElementById('synctagbtn').click();return true})()", &(int){0});
    ok("from the sheet the tag field starts empty", cdp_wait_bool(c,
        "!document.getElementById('synctag').hidden&&document.getElementById('stag').value===''", 3000) == 0);
    cdp_eval_bool(c, "(function(){closeSync();location.hash='#tags';setView('tags');return true})()", &(int){0});
    ok("a tag's menu offers Sync this tag, and it opens the pane with the tag", cdp_wait_bool(c,
        "(function(){var b=[].filter.call(document.querySelectorAll('.tagrow .pop button'),function(x){return x.textContent==='Sync this tag'});"
        "if(!b.length)return false;b[0].click();return !document.getElementById('synctag').hidden&&document.getElementById('stag').value!==''})()", 5000) == 0);
    cdp_eval_bool(c, "(function(){closeSync();setView('timeline');return true})()", &(int){0});

    /* ---- Delete all these items --------------------------------------
     * A menu beside the count deletes the set a tag search matches, to the end
     * of its pages. 120 items under 'bulk' are more than the embedded page
     * loads at once (100), 7 of them carry a second tag, and the page asks in
     * requests of gdPage ids, lowered here so that both loops run three times.
     * setTimeout is wrapped to read the Undo window without waiting it out. */
#define ASK(keys) RUN("window.__k=null;fetch('/api/get?keys=" keys "').then(function(r){return r.text()}).then(function(t){window.__k=t})")
#define GONE(keys) RUN("window.__k=null;(function p(){fetch('/api/get?keys=" keys "').then(function(r){return r.text()})" \
                       ".then(function(t){if(t.trim()==='')window.__k='gone';else window.__st0.call(window,p,100)})})()")
#define NLINES "window.__k.split('\\n').filter(function(s){return s.length}).length"
#define OPENGRP RUN(EL("grpbtn") ".click();" EL("grpdel") ".click()")
#define SHOWN(id) "(" EL(id) ".hidden===false&&" EL(id) ".offsetParent!==null)"
    RUN("window.__p=0;window.__st=[];window.__st0=window.setTimeout;"
        "window.setTimeout=function(f,ms){window.__st.push(ms);return window.__st0.call(window,f,ms)};"
        "window.__of=window.fetch;"
        "(async function(){var put=function(k,v){return fetch('/api/put?keys='+encodeURIComponent(k),{method:'POST',body:v})};"
        "for(var i=0;i<120;i++)await put(i<7?'bulk extra':'bulk','blk-'+i);"
        "await put('solo','solo-item');await put('pairx pairz','pair-a');await put('pairx pairy pairz','pair-b');"
        "await put('memo','memo mentions pairx');await put('oldtag','ren-1');await put('oldtag','ren-2');"
        "await put('target','ren-3');window.__p=1})()");
    ok("seed 120 items under one tag", cdp_wait_bool(c, "window.__p===1", 60000) == 0);
    RUN(EL("q") ".value='solo';setView('recall')");
    ok("a search with one result offers no menu", cdp_wait_bool(c,
        EL("count") ".textContent==='1 result'&&" EL("grpw") ".hidden===true", 5000) == 0);
    RUN(EL("q") ".value='bulk';setView('recall')");
    ok("a tag search with two or more results shows the menu button", cdp_wait_bool(c,
        EL("grpbtn") ".offsetParent!==null&&" EL("grpbtn") ".getAttribute('aria-label')==='Actions for these results'", 5000) == 0);
    ok("it sits beside the count", truthy(c, EL("count") ".nextElementSibling.id==='grpw'"));
    RUN(EL("grpbtn") ".click()");
    ok("its menu has the synonyms of the one tag, and the delete", cdp_wait_bool(c,
        EL("grpmenu") ".hidden===false&&[].map.call(" EL("grpmenu") ".querySelectorAll('button'),function(b){return b.textContent}).join('|')==='Synonyms of bulk|Delete all these items'", 3000) == 0);
    RUN(EL("grpdel") ".click()");
    ok("the item opens a sheet, and the menu closes", cdp_wait_bool(c,
        EL("gsheet") ".hidden===false&&" EL("grpmenu") ".hidden===true", 8000) == 0);
    ok("the title counts every match, loaded or not", truthy(c,
        EL("gstitle") ".textContent==='Delete 120 items?'"
        "&&(!" EL("rcmore") "||document.querySelectorAll('#out .hit').length===100)"));
    ok("the body names the query", truthy(c,
        EL("gsbody") ".textContent==='The 120 items found by bulk are deleted here, and on your other devices at the next sync.'"));
    ok("and says how many carry other tags", truthy(c,
        SHOWN("gsmore") "&&" EL("gsmore") ".textContent==='7 of them also have other tags.'"));
    ok("no text matches on screen: no sentence about them", truthy(c, EL("gstext") ".hidden===true"));
    ok("Cancel has the focus, the other button is the destructive one", truthy(c,
        "document.activeElement.id==='gscancel'&&" EL("gscancel") ".textContent==='Cancel'"
        "&&" EL("gsgo") ".textContent==='Delete 120 items'&&" EL("gsgo") ".className==='danger-btn'"));
    RUN(EL("gscancel") ".click()");
    ok("Cancel closes the sheet", cdp_wait_bool(c, EL("gsheet") ".hidden===true&&grpRows().length>=100", 3000) == 0);
    ok("and deletes nothing", ASK("bulk") == 0 && cdp_wait_bool(c, "window.__k!==null&&" NLINES "===120", 5000) == 0);
    RUN("gdPage=50;window.__st=[];window.__n=0;"
        "window.fetch=function(u,o){if((''+u).indexOf('/api/del-ids')===0)window.__n++;return window.__of.call(window,u,o)}");
    OPENGRP;
    cdp_wait_bool(c, EL("gsheet") ".hidden===false", 8000);
    ok("paged 50 at a time the count is the same", truthy(c, EL("gstitle") ".textContent==='Delete 120 items?'"
        "&&" EL("gsmore") ".textContent==='7 of them also have other tags.'"));
    RUN(EL("gsgo") ".click()");
    ok("confirming hides the rows and the menu", cdp_wait_bool(c,
        EL("gsheet") ".hidden===true&&grpRows().length===0&&" EL("grpw") ".hidden===true&&!" EL("rcmore")
        "&&" EL("count") ".textContent==='0 results'", 3000) == 0);
    ok("behind 'Deleted 120 items' with Undo, for 8 s", truthy(c,
        "!" EL("toast") ".hidden&&" EL("toast") ".firstChild.textContent==='Deleted 120 items'"
        "&&!" EL("toastundo") ".hidden&&window.__st.indexOf(8000)>=0"));
    ok("nothing is deleted inside the window", ASK("bulk") == 0 &&
        cdp_wait_bool(c, "window.__k!==null&&" NLINES "===120&&window.__n===0", 5000) == 0);
    RUN(EL("toastundo") ".click()");
    ok("Undo runs the search again and the rows are back", cdp_wait_bool(c,
        EL("toast") ".hidden&&grpRows().length>=100&&" EL("grpbtn") ".offsetParent!==null", 5000) == 0);
    ok("with every item still in the engine", ASK("bulk") == 0 &&
        cdp_wait_bool(c, "window.__k!==null&&" NLINES "===120&&window.__n===0", 5000) == 0);
    OPENGRP;
    cdp_wait_bool(c, EL("gsheet") ".hidden===false", 8000);
    RUN(EL("gsgo") ".click();delFlush()");
    ok("when the window closes the items are gone from the engine", GONE("bulk") == 0 &&
        cdp_wait_bool(c, "window.__k==='gone'", 15000) == 0);
    ok("in three requests of 50 ids", truthy(c, "window.__n===3"));
    ok("under their other tag too", ASK("extra") == 0 && cdp_wait_bool(c, "window.__k!==null&&" NLINES "===0", 5000) == 0);
    ok("an item outside the search remains", ASK("solo") == 0 &&
        cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('solo-item')>=0", 5000) == 0);
    /* the query as searched: the project first; M = 1 reads in the singular */
    RUN("projApply('pairx');" EL("q") ".value='pairz';setView('recall')");
    cdp_wait_bool(c, EL("grpbtn") ".offsetParent!==null", 5000);
    OPENGRP;
    ok("inside a project the query names the project first", cdp_wait_bool(c,
        EL("gsheet") ".hidden===false&&" EL("gstitle") ".textContent==='Delete 2 items?'"
        "&&" EL("gsbody") ".textContent==='The 2 items found by pairx pairz are deleted here, and on your other devices at the next sync.'", 8000) == 0);
    ok("one item with another tag reads in the singular", truthy(c,
        SHOWN("gsmore") "&&" EL("gsmore") ".textContent==='1 of them also has other tags.'"));
    cdp_key(c, "Escape");
    ok("Escape closes the sheet", cdp_wait_bool(c, EL("gsheet") ".hidden===true", 3000) == 0);
    /* Any tag: the tags joined by " or ", and no sentence about other tags */
    RUN("projApply('');" EL("anyk") ".setAttribute('aria-pressed','true');" EL("q") ".value='pairx memo';setView('recall')");
    cdp_wait_bool(c, EL("grpbtn") ".offsetParent!==null&&grpRows().length===3", 5000);
    OPENGRP;
    ok("with Any tag on the query is joined by or", cdp_wait_bool(c,
        EL("gsheet") ".hidden===false&&" EL("gstitle") ".textContent==='Delete 3 items?'"
        "&&" EL("gsbody") ".textContent==='The 3 items found by pairx or memo are deleted here, and on your other devices at the next sync.'"
        "&&" EL("gsmore") ".hidden===true", 8000) == 0);
    RUN(EL("gscancel") ".click();" EL("anyk") ".setAttribute('aria-pressed','false');" EL("q") ".value='pairx';setView('recall')");
    /* text matches on screen stay; a reply that counts fewer than asked says so */
    cdp_wait_bool(c, "!!" EL("vsep") "&&" EL("grpbtn") ".offsetParent!==null", 5000);
    OPENGRP;
    ok("text matches on screen are said to stay", cdp_wait_bool(c,
        EL("gsheet") ".hidden===false&&" EL("gstitle") ".textContent==='Delete 2 items?'"
        "&&" SHOWN("gstext") "&&" EL("gstext") ".textContent==='The items found by their text stay.'"
        "&&" EL("gsmore") ".textContent==='2 of them also have other tags.'", 8000) == 0);
    RUN("window.fetch=function(u,o){if((''+u).indexOf('/api/del-ids')===0)return Promise.resolve(new Response('deleted 1\\n'));"
        "return window.__of.call(window,u,o)};" EL("gsgo") ".click()");
    ok("the text match stays on screen, and the count is its own", cdp_wait_bool(c,
        EL("count") ".textContent==='1 result'&&grpRows().length===0"
        "&&[].filter.call(document.querySelectorAll('#out .hit'),function(r){return r.style.display!=='none'&&r.innerText.indexOf('memo mentions pairx')>=0}).length===1", 3000) == 0);
    RUN("delFlush()");
    ok("fewer deleted than asked says how many", cdp_wait_bool(c,
        "!" EL("toast") ".hidden&&" EL("toast") ".firstChild.textContent==='Couldn\\'t delete 1 of 2 items.'", 5000) == 0);
    RUN("window.fetch=window.__of;setView('recall')");
    cdp_wait_bool(c, EL("grpbtn") ".offsetParent!==null", 5000);
    OPENGRP;
    cdp_wait_bool(c, EL("gsheet") ".hidden===false", 8000);
    RUN(EL("gsgo") ".click();setView('timeline')");
    ok("leaving the view deletes the set", GONE("pairx") == 0 && cdp_wait_bool(c, "window.__k==='gone'", 10000) == 0);
    ok("and the item found by its text is still there", ASK("memo") == 0 &&
        cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('memo mentions pairx')>=0", 5000) == 0);
    ok("away from Search the menu button is hidden", truthy(c, EL("grpw") ".hidden===true"));

    /* ---- the same menu, after review ------------------------------------
     * Results found only by their text have no menu. Any tag inside a project:
     * the set is the project's share, and the query reads "a or b in project".
     * The count line says Counting while the ids are read. A search changed
     * meanwhile, or a dead server, opens no sheet. A single delete that leaves
     * one row takes the menu away. A new search, or a sync, settles a pending
     * delete first. */
#define NOTE(t) "(!" EL("toast") ".hidden&&" EL("toast") ".firstChild.textContent==='" t "')"
    RUN("window.__p=0;(async function(){var put=function(k,v){return fetch('/api/put?keys='+encodeURIComponent(k),{method:'POST',body:v})};"
        "await put('gwork gtrip','gx-1');await put('gwork gitaly','gx-2');await put('gtrip','gx-3');"
        "await put('gt1','zebratext one');await put('gt2','zebratext two');"
        "await put('gsync','gs-1');await put('gsync','gs-2');window.__p=1})()");
    cdp_wait_bool(c, "window.__p===1", 10000);
    RUN(EL("q") ".value='zebratext';setView('recall')");
    ok("two results found only by their text offer no menu", cdp_wait_bool(c,
        "!!" EL("vsep") "&&document.querySelectorAll('#out .hit').length===2", 5000) == 0
        && truthy(c, "grpRows().length===0&&" EL("grpw") ".hidden===true"));
    RUN("projApply('gwork');" EL("anyk") ".setAttribute('aria-pressed','true');" EL("q") ".value='gtrip gitaly';setView('recall')");
    ok("Any tag inside a project lists the project's share", cdp_wait_bool(c,
        EL("grpbtn") ".offsetParent!==null&&grpRows().length===2&&" EL("count") ".textContent==='2 results'", 5000) == 0);
    RUN("window.__g=0;grpOpen().then(function(){window.__g=1});window.__c=" EL("count") ".textContent");
    ok("and the sheet counts that share, the project named last", cdp_wait_bool(c,
        EL("gsheet") ".hidden===false&&" EL("gstitle") ".textContent==='Delete 2 items?'"
        "&&" EL("gsbody") ".textContent==='The 2 items found by gtrip or gitaly in gwork are deleted here, and on your other devices at the next sync.'"
        "&&" EL("gsmore") ".hidden===true", 8000) == 0);
    ok("the count line said Counting meanwhile, and is back", truthy(c,
        "window.__c==='Counting'&&" EL("count") ".textContent==='2 results'"));
    ok("a long tag wraps inside both sheets", truthy(c,
        "getComputedStyle(document.querySelector('#gsheet .card')).overflowWrap==='anywhere'"
        "&&getComputedStyle(document.querySelector('#rsheet .card')).overflowWrap==='anywhere'"));
    RUN(EL("gscancel") ".click();window.__g=0;grpOpen().then(function(){window.__g=1});rcOr=''");
    ok("a search that changed while counting gets no sheet", cdp_wait_bool(c, "window.__g===1", 8000) == 0
        && truthy(c, EL("gsheet") ".hidden===true&&" EL("count") ".textContent==='2 results'"));
    RUN("rcOr='&or=1';window.fetch=function(u,o){if((''+u).indexOf('/api/get')===0)return Promise.reject(new Error('down'));"
        "return window.__of.call(window,u,o)};window.__g=0;grpOpen().then(function(){window.__g=1})");
    ok("a dead server while counting says so, with no sheet", cdp_wait_bool(c, "window.__g===1", 8000) == 0
        && truthy(c, NOTE("Couldn\\'t reach AIS.") "&&" EL("gsheet") ".hidden===true&&" EL("count") ".textContent==='2 results'"));
    RUN("window.fetch=window.__of;delRec(grpRows()[0].dataset.id)");
    ok("a single delete that leaves one row takes the menu away", cdp_wait_bool(c,
        "grpRows().length===1&&" EL("grpw") ".hidden===true", 3000) == 0);
    RUN("delUndo()");
    ok("and its Undo brings the menu back", cdp_wait_bool(c,
        "grpRows().length===2&&" EL("grpbtn") ".offsetParent!==null", 3000) == 0);
    OPENGRP;
    cdp_wait_bool(c, EL("gsheet") ".hidden===false", 8000);
    RUN(EL("gsgo") ".click()");
    cdp_wait_bool(c, NOTE("Deleted 2 items"), 3000);
    RUN(EL("anyk") ".click()");                  /* a new search without a view change */
    ok("a new search settles a pending delete", cdp_wait_bool(c, "delCommit===null&&" EL("toast") ".hidden", 3000) == 0
        && GONE("gwork") == 0 && cdp_wait_bool(c, "window.__k==='gone'", 10000) == 0);
    ok("and the item outside the project is still there", ASK("gtrip") == 0 &&
        cdp_wait_bool(c, "window.__k!==null&&" NLINES "===1&&window.__k.indexOf('gx-3')>=0", 5000) == 0);
    RUN("projApply('');window.fetch=function(u,o){if((''+u).indexOf('/api/del-ids')===0)return Promise.resolve(new Response('deleted 0\\n'));"
        "return window.__of.call(window,u,o)};grpCommit(['999999'])");
    ok("one item that stayed reads in the singular", cdp_wait_bool(c, NOTE("Couldn\\'t delete 1 of 1 item."), 5000) == 0);
    RUN("window.fetch=function(u,o){if((''+u).indexOf('/api/del-ids')===0)return Promise.reject(new Error('down'));"
        "return window.__of.call(window,u,o)};grpCommit(['999999'])");
    ok("a dead server while deleting says so", cdp_wait_bool(c, NOTE("Couldn\\'t reach AIS."), 5000) == 0);
    RUN("window.fetch=window.__of;" EL("q") ".value='gsync';setView('recall')");
    cdp_wait_bool(c, EL("grpbtn") ".offsetParent!==null", 5000);
    OPENGRP;
    cdp_wait_bool(c, EL("gsheet") ".hidden===false", 8000);
    RUN(EL("gsgo") ".click()");
    cdp_wait_bool(c, NOTE("Deleted 2 items"), 3000);
    /* a join to a port where nothing listens: the request is sent, the sync fails */
    RUN("openSync();syncJoinPane();" EL("jaddr") ".value='http://127.0.0.1:9';" EL("jtok") ".value='abc';syncJoinGo()");
    ok("starting a sync settles a pending delete first", cdp_wait_bool(c, "delCommit===null", 3000) == 0
        && GONE("gsync") == 0 && cdp_wait_bool(c, "window.__k==='gone'", 10000) == 0);
    RUN("closeSync();" EL("q") ".value='';setView('timeline')");

    /* ---- Rename tag ---------------------------------------------------
     * On the Tags row menu, between Synonyms and Remove tag. A sheet with
     * one field; the rename is deferred behind a 5 s Undo like Remove tag; a
     * name another tag has merges the two; the project follows its tag. */
#define RNITEM(k) "[].filter.call(" TAGROW(k) ".querySelectorAll('.pop button'),function(x){return x.textContent==='Rename tag'})[0]"
#define TYPE(v) RUN("var i=" EL("rsname") ";i.value='" v "';i.dispatchEvent(new Event('input'))")
#define ONETAG "One tag: no space, comma or |, and no leading -."
    RUN("gdPage=500;location.hash='#tags';setView('tags')");
    ok("tags view lists the tag to rename", cdp_wait_bool(c, "!!" TAGROW("oldtag"), 5000) == 0);
    ok("the row menu holds Rename tag in its place", truthy(c,
        "[].map.call(" TAGROW("oldtag") ".querySelectorAll('.pop button'),function(x){return x.textContent}).join('|')"
        "==='Make it the project|Sync this tag|Synonyms|Rename tag|Remove tag|Delete 2 items'"));
    RUN(TAGROW("oldtag") ".querySelector('.tagmenu').click();" RNITEM("oldtag") ".click()");
    ok("Rename tag opens a sheet titled for the tag", cdp_wait_bool(c,
        EL("rsheet") ".hidden===false&&" EL("rstitle") ".textContent==='Rename oldtag'"
        "&&" TAGROW("oldtag") ".querySelector('.pop').hidden===true", 3000) == 0);
    ok("one field, labelled New name, filled with the tag", truthy(c,
        "document.querySelector('label[for=rsname]').textContent==='New name'&&" EL("rsname") ".value==='oldtag'"
        "&&document.querySelectorAll('#rsheet input').length===1"));
    ok("no autocorrect, no capitalisation", truthy(c,
        EL("rsname") ".getAttribute('autocorrect')==='off'&&" EL("rsname") ".getAttribute('autocapitalize')==='off'"));
    ok("Cancel and Rename, Rename off while the name is unchanged", truthy(c,
        EL("rscancel") ".textContent==='Cancel'&&" EL("rsgo") ".textContent==='Rename'&&" EL("rsgo") ".disabled===true"
        "&&" EL("rshelp") ".hidden===true"));
    TYPE("");
    ok("off while the field is empty", truthy(c, EL("rsgo") ".disabled===true&&" EL("rshelp") ".hidden===true"));
    TYPE("OLDTAG");
    ok("off for the same name in another case", truthy(c, EL("rsgo") ".disabled===true&&" EL("rshelp") ".hidden===true"));
    TYPE("two words");
    ok("a space is not one tag, and the sheet says so", truthy(c,
        EL("rsgo") ".disabled===true&&" SHOWN("rshelp") "&&" EL("rshelp") ".textContent==='" ONETAG "'"));
    TYPE("a,b");
    ok("nor is a comma", truthy(c, EL("rsgo") ".disabled===true&&" EL("rshelp") ".textContent==='" ONETAG "'"));
    TYPE("a|b");
    ok("nor a bar", truthy(c, EL("rsgo") ".disabled===true&&" EL("rshelp") ".textContent==='" ONETAG "'"));
    TYPE("-x");
    ok("nor a leading dash", truthy(c, EL("rsgo") ".disabled===true&&" EL("rshelp") ".textContent==='" ONETAG "'"));
    TYPE("target");
    ok("another tag's name says the items join it", truthy(c,
        EL("rsgo") ".disabled===false&&" SHOWN("rshelp")
        "&&" EL("rshelp") ".textContent==='target already has 1 item. The items tagged oldtag join them.'"));
    TYPE("newtag");
    ok("a free name turns Rename on, with nothing under the field", truthy(c,
        EL("rsgo") ".disabled===false&&" EL("rshelp") ".hidden===true"));
    RUN(EL("rscancel") ".click()");
    ok("Cancel closes the sheet and renames nothing", cdp_wait_bool(c,
        EL("rsheet") ".hidden===true&&!!" TAGROW("oldtag") "&&delCommit===null", 3000) == 0);
    RUN("window.__st=[];" RNITEM("oldtag") ".click()");
    TYPE("newtag");
    RUN(EL("rsgo") ".click()");
    ok("the row shows the new name at once", cdp_wait_bool(c,
        EL("rsheet") ".hidden===true&&!!" TAGROW("newtag") "&&!" TAGROW("oldtag"), 3000) == 0);
    ok("behind 'Renamed oldtag to newtag' with Undo, for 5 s", truthy(c,
        "!" EL("toast") ".hidden&&" EL("toast") ".firstChild.textContent==='Renamed oldtag to newtag'"
        "&&!" EL("toastundo") ".hidden&&window.__st.indexOf(5000)>=0"));
    ok("the engine has not heard of it yet", ASK("oldtag") == 0 &&
        cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('ren-1')>=0&&window.__k.indexOf('ren-2')>=0", 5000) == 0);
    RUN(EL("toastundo") ".click()");
    ok("Undo puts the old name back", cdp_wait_bool(c,
        EL("toast") ".hidden&&!!" TAGROW("oldtag") "&&!" TAGROW("newtag") "&&delCommit===null", 3000) == 0);
    RUN(RNITEM("oldtag") ".click()");
    TYPE("newtag");
    /* a tap on the renamed row's name is "moving on": it commits, then searches the NEW name */
    RUN(EL("rsgo") ".click();" TAGROW("newtag") ".querySelector('.taglink').click()");
    ok("a tap on the renamed row searches the new name", cdp_wait_bool(c,
        "view==='recall'&&" EL("q") ".value==='newtag'&&" EL("out") ".innerText.indexOf('ren-1')>=0"
        "&&" EL("out") ".innerText.indexOf('ren-2')>=0", 5000) == 0);
    ok("the old tag is empty", ASK("oldtag") == 0 && cdp_wait_bool(c, "window.__k!==null&&" NLINES "===0", 5000) == 0);
    ok("the new tag holds the items", ASK("newtag") == 0 &&
        cdp_wait_bool(c, "window.__k!==null&&" NLINES "===2&&window.__k.indexOf('ren-1')>=0&&window.__k.indexOf('ren-2')>=0", 5000) == 0);
    /* into a tag that exists: the renamed row hides, and the two merge */
    RUN(EL("q") ".value='';setView('tags')");
    cdp_wait_bool(c, "!!" TAGROW("newtag") "&&!!" TAGROW("target"), 5000);
    RUN(RNITEM("newtag") ".click()");
    TYPE("target");
    RUN(EL("rsgo") ".click()");
    ok("renamed into an existing tag, its row hides", cdp_wait_bool(c,
        TAGROW("newtag") ".style.display==='none'&&" TAGROW("target") ".style.display===''", 3000) == 0);
    RUN("delFlush()");
    ok("and the two tags merge", cdp_wait_bool(c,
        "!" TAGROW("newtag") "&&!!" TAGROW("target") "&&" TAGROW("target") ".querySelector('.tagcount').textContent==='3'", 5000) == 0
        && ASK("target") == 0
        && cdp_wait_bool(c, "window.__k!==null&&" NLINES "===3&&window.__k.indexOf('ren-1')>=0&&window.__k.indexOf('ren-3')>=0", 5000) == 0);
    /* the project follows its tag */
    RUN("projApply('target')");
    cdp_wait_bool(c, "!!document.querySelector('.tagrow.proj')&&!!" TAGROW("target"), 5000);
    RUN(RNITEM("target") ".click()");
    TYPE("Финал");                     /* the tag's name is in small letters */
    RUN(EL("rsgo") ".click()");
    ok("inside the Undo window the project keeps its name", truthy(c, "proj==='target'"));
    RUN("delFlush()");
    ok("renaming the project's tag renames the project", cdp_wait_bool(c,
        "proj==='финал'&&localStorage.getItem('ais.project:'+lib)==='финал'&&" EL("pname") ".textContent==='финал'"
        "&&!!document.querySelector('.tagrow.proj')&&document.querySelector('.tagrow.proj .taglink').textContent==='финал'", 5000) == 0);
    /* Escape closes the sheet; Enter in the field is Rename, when Rename is on */
    RUN(RNITEM("gt2") ".click()");
    cdp_wait_bool(c, EL("rsheet") ".hidden===false", 3000);
    cdp_key(c, "Escape");
    ok("Escape closes the Rename sheet and renames nothing", cdp_wait_bool(c,
        EL("rsheet") ".hidden===true&&delCommit===null&&!!" TAGROW("gt2"), 3000) == 0);
    RUN(RNITEM("gt2") ".click()");
    TYPE("");
    cdp_key(c, "Enter");
    ok("Enter does nothing while Rename is off", truthy(c, EL("rsheet") ".hidden===false&&delCommit===null"));
    TYPE("gt8");
    cdp_key(c, "Enter");
    ok("Enter renames when Rename is on", cdp_wait_bool(c,
        EL("rsheet") ".hidden===true&&" NOTE("Renamed gt2 to gt8") "&&!!" TAGROW("gt8"), 3000) == 0);
    RUN("delUndo()");
    /* the reply is held back: once the rename is sent, the row's own menu answers */
    RUN("window.__hold=null;window.fetch=function(u,o){if((''+u).indexOf('/api/rename-tag')===0)"
        "return new Promise(function(res){window.__hold=function(){window.__of.call(window,u,o).then(res)}});"
        "return window.__of.call(window,u,o)};" RNITEM("gt1") ".click()");
    TYPE("gt9");
    RUN(EL("rsgo") ".click();delFlush();" TAGROW("gt9") ".querySelector('.tagmenu').click()");
    ok("once the rename is sent the row's menu opens again", cdp_wait_bool(c,
        "window.__hold!==null&&" TAGROW("gt9") ".querySelector('.pop').hidden===false", 3000) == 0);
    RUN("closePops();window.fetch=window.__of;window.__hold()");
    ok("and the held rename lands", GONE("gt1") == 0 && cdp_wait_bool(c, "window.__k==='gone'", 5000) == 0
        && ASK("gt9") == 0 && cdp_wait_bool(c, "window.__k!==null&&window.__k.indexOf('zebratext one')>=0", 5000) == 0);
    /* a refusal: the sentence, the old name back in the list, the project too */
    cdp_wait_bool(c, "!!" TAGROW("финал"), 5000);
    RUN("window.fetch=function(u,o){if((''+u).indexOf('/api/rename-tag')===0)return Promise.resolve(new Response('cannot rename\\n',{status:400}));"
        "return window.__of.call(window,u,o)};" RNITEM("финал") ".click()");
    TYPE("zzz");
    RUN(EL("rsgo") ".click();delFlush()");
    ok("a refused rename says so", cdp_wait_bool(c,
        "!" EL("toast") ".hidden&&" EL("toast") ".firstChild.textContent==='Couldn\\'t rename that tag.'", 5000) == 0);
    ok("and the list and the project keep the old name", cdp_wait_bool(c,
        "proj==='финал'&&!!" TAGROW("финал") "&&!" TAGROW("zzz"), 5000) == 0);
    RUN("window.fetch=window.__of;window.setTimeout=window.__st0;projApply('');" EL("q") ".value='';setView('timeline')");

    /* ---- Synonyms -----------------------------------------------------
     * On the Tags row menu. A sheet with the tag's synonyms and a field to add
     * one; each change is saved at once. A search, its Delete all these items
     * and the project read synonyms as one tag; Delete N items under a tag and
     * the count on its row do not. */
#define SYNITEM(k) "[].filter.call(" TAGROW(k) ".querySelectorAll('.pop button'),function(x){return x.textContent==='Synonyms'})[0]"
#define STYPE(v) RUN("var i=" EL("ssname") ";i.value='" v "';i.dispatchEvent(new Event('input'))")
#define SCHIPS "[].map.call(document.querySelectorAll('#sschips .chip'),function(x){return x.firstChild.textContent}).join('|')"
#define SYNROW(k) TAGROW(k) ".querySelector('.tagsyn').textContent"
#define SCROSS(k) "[].filter.call(document.querySelectorAll('#sschips .chip'),function(x){return x.firstChild.textContent==='" k "'})[0].querySelector('button')"
#define SSUGGEST "[].map.call(document.querySelectorAll('#sssuggest .chip'),function(x){return x.textContent}).join('|')"
    RUN("window.__p=0;(async function(){var put=function(k,v){return fetch('/api/put?keys='+encodeURIComponent(k),{method:'POST',body:v})};"
        "await put('sypass','sy-1');await put('sypassword','sy-2');await put('sypassword sybank','sy-3');window.__p=1})()");
    cdp_wait_bool(c, "window.__p===1", 5000);
    RUN("location.hash='#tags';setView('tags')");
    cdp_wait_bool(c, "!!" TAGROW("sypass"), 5000);
    ok("a row's menu opens inside the window, up or down", truthy(c,
        "[].slice.call(document.querySelectorAll('.tagrow')).filter(function(r){var b=r.getBoundingClientRect();return b.top>=0&&b.bottom<=innerHeight})"
        ".map(function(r){var p=r.querySelector('.pop');r.querySelector('.tagmenu').click();var b=p.getBoundingClientRect();closePops();"
        "return b.height>0&&(b.bottom<=innerHeight+1&&b.top>=-1||b.height>innerHeight/2)}).every(function(x){return x})"));
    RUN(TAGROW("sypass") ".querySelector('.tagmenu').click();" SYNITEM("sypass") ".click()");
    ok("Synonyms opens a sheet titled for the tag, ready to type", cdp_wait_bool(c,
        EL("ssheet") ".hidden===false&&" EL("sstitle") ".textContent==='Synonyms of sypass'"
        "&&document.activeElement.id==='ssname'&&" EL("ssadd") ".disabled&&" SCHIPS "===''"
        "&&" EL("ssheet") ".innerText.indexOf('A search for one finds the items of all. Each item keeps its own tags.')>=0", 3000) == 0);
    STYPE("SYPASS");
    ok("Add is off for the tag itself in capitals", truthy(c, EL("ssadd") ".disabled&&" EL("sshelp") ".hidden"));
    STYPE("two words");
    ok("and for what is not one tag, which the sheet says", truthy(c,
        EL("ssadd") ".disabled&&" SHOWN("sshelp") "&&" EL("sshelp") ".textContent==='" ONETAG "'"));
    STYPE("sypwd");
    ok("a tag without items can be a synonym", truthy(c,
        "!" EL("ssadd") ".disabled&&" EL("sshelp") ".textContent==='No item is tagged sypwd yet.'"));
    STYPE("due:2028-11");
    ok("a due date is none", truthy(c,
        EL("ssadd") ".disabled&&" EL("sshelp") ".textContent==='A due date has no synonyms.'"));
    STYPE("SyPassword");
    ok("a tag with items says how many", truthy(c,
        "!" EL("ssadd") ".disabled&&" EL("sshelp") ".textContent==='sypassword has 2 items.'"));
    STYPE("sypas");
    ok("the suggestions leave the tag itself out", cdp_wait_bool(c, SSUGGEST "==='sypassword'", 5000) == 0);
    RUN("document.querySelector('#sssuggest .chip').click()");
    ok("a tap on one adds it, and the sheet waits for another", cdp_wait_bool(c,
        SCHIPS "==='sypassword'&&" EL("ssname") ".value===''&&" EL("ssadd") ".disabled&&!" EL("ssheet") ".hidden", 5000) == 0);
    STYPE("sypwd");
    cdp_key(c, "Enter");
    ok("Enter adds too", cdp_wait_bool(c, SCHIPS "==='sypassword|sypwd'", 5000) == 0);
    ok("both rows name the synonyms, and keep their own counts", truthy(c,
        SYNROW("sypass") "==='= sypassword, sypwd'&&" SYNROW("sypassword") "==='= sypass, sypwd'"
        "&&" TAGROW("sypass") ".querySelector('.tagcount').textContent==='1'"
        "&&" TAGROW("sypassword") ".querySelector('.tagcount').textContent==='2'"));
    cdp_key(c, "Escape");
    ok("Escape closes the sheet", cdp_wait_bool(c, EL("ssheet") ".hidden", 3000) == 0);
    RUN(TAGROW("sypass") ".querySelector('.taglink').click()");
    ok("a tap on one tag finds the items of all", cdp_wait_bool(c,
        "view==='recall'&&['sy-1','sy-2','sy-3'].every(function(s){return " EL("out") ".innerText.indexOf(s)>=0})", 5000) == 0);
    ok("and a line above them says whose they are", cdp_wait_bool(c,
        "!!" EL("synline") "&&" EL("out") ".firstChild.id==='synline'&&" EL("synline") ".textContent==='Also the items tagged sypassword, sypwd.'", 5000) == 0);
    RUN("grpOpen()");
    ok("Delete all these items names the synonyms, and counts them as one tag", cdp_wait_bool(c,
        "!" EL("gsheet") ".hidden&&" EL("gsbody") ".textContent==='The 3 items found by sypass (also sypassword, sypwd) are deleted here,"
        " and on your other devices at the next sync.'&&" EL("gsmore") ".textContent==='1 of them also has other tags.'", 5000) == 0);
    RUN(EL("gscancel") ".click();" EL("q") ".value='sypwd sypassword';setView('recall')");
    cdp_wait_bool(c, "view==='recall'&&" EL("out") ".innerText.indexOf('sy-1')>=0", 5000);
    RUN("grpOpen()");
    ok("and each once, when the search has two of them", cdp_wait_bool(c,
        "!" EL("gsheet") ".hidden&&" EL("gsbody") ".textContent.indexOf('found by sypwd sypassword (also sypass) are')>0", 5000) == 0);
    RUN(EL("gscancel") ".click();openDelUnder('sypass')");
    ok("Delete under a tag previews the items of that tag alone", cdp_wait_bool(c,
        "!" EL("dsheet") ".hidden&&" EL("dsheet") ".innerText.indexOf('sy-1')>=0&&" EL("dsheet") ".innerText.indexOf('sy-2')<0", 5000) == 0);
    RUN("closeDel();projApply('sypass');setView('timeline')");
    ok("a project shows the items of its synonyms", cdp_wait_bool(c,
        EL("out") ".innerText.indexOf('sy-1')>=0&&" EL("out") ".innerText.indexOf('sy-2')>=0", 5000) == 0);
    RUN(EL("q") ".value='sybank';setView('recall')");
    ok("the line under a search in it names them", cdp_wait_bool(c,
        "!!" EL("scope") "&&" EL("scope") ".textContent.indexOf('Only items tagged sypass (also sypassword, sypwd). ')===0", 5000) == 0);
    RUN("grpOpen()");
    ok("Delete all these items in it too", cdp_wait_bool(c,
        "!" EL("gsheet") ".hidden&&" EL("gsbody") ".textContent.indexOf('found by sypass sybank (also sypassword, sypwd) is')>0", 5000) == 0);
    RUN(EL("gscancel") ".click()");
    /* a note under a synonym of the project is in it */
#define SAVEAS(k) RUN("openSheet();vkOut=true;" EL("v") ".value='sy-out " k "';" EL("vk") ".value='" k "';" EL("toast") ".firstChild.textContent='';window.__p=0;save().then(function(){window.__p=1})")
    SAVEAS("sypwd");
    cdp_wait_bool(c, "window.__p===1", 5000);
    ok("saved without the project's tag but under its synonym is not outside it", truthy(c,
        EL("toast") ".firstChild.textContent.indexOf('Saved outside')<0"));
    SAVEAS("syelse");
    ok("and under neither is", cdp_wait_bool(c, EL("toast") ".firstChild.textContent==='Saved outside sypass'", 5000) == 0);
    RUN(EL("anyk") ".setAttribute('aria-pressed','true');" EL("q") ".value='sybank sypwd';setView('recall')");
    ok("and a search for any of the tags inside it too", cdp_wait_bool(c,
        "view==='recall'&&" EL("out") ".innerText.indexOf('sy-3')>=0", 5000) == 0);
    RUN(EL("anyk") ".setAttribute('aria-pressed','false');projApply('');" EL("q") ".value='';setView('tags')");
    cdp_wait_bool(c, "!!" TAGROW("sypassword"), 5000);
    /* what the engine answers instead of done */
    RUN("window.fetch=function(u,o){if((''+u).indexOf('/api/synonym?')===0)return window.__no();return window.__of.call(window,u,o)};" SYNITEM("sypassword") ".click()");
    RUN("window.__no=function(){return Promise.resolve(new Response('too many synonyms\\n',{status:400}))}");
    STYPE("syq");
    RUN(EL("ssadd") ".click()");
    ok("a full group says so, and what was typed stays", cdp_wait_bool(c,
        EL("sshelp") ".textContent==='At most 32 tags can be synonyms.'&&" EL("ssname") ".value==='syq'", 3000) == 0);
    RUN("window.__no=function(){return Promise.reject(new TypeError('x'))}");
    RUN(EL("ssadd") ".click()");
    ok("so does a server that is gone", cdp_wait_bool(c,
        EL("sshelp") ".textContent==='Couldn\\'t reach AIS.'&&!" EL("ssadd") ".disabled", 3000) == 0);
    RUN("window.fetch=window.__of;window.__p=0;(async function(){var w=function(n){return new Promise(function(r){setTimeout(r,n)})};await w(450);"
        SCROSS("sypass") ".click();while(" SCHIPS "!=='sypwd')await w(5);" SCROSS("sypwd") ".click();await w(500);window.__p=1})()");
    ok("a double tap on a cross takes one out, the others stay synonyms", cdp_wait_bool(c,
        "window.__p===1&&" SCHIPS "==='sypwd'&&" SYNROW("sypass") "===''&&" SYNROW("sypassword") "==='= sypwd'", 5000) == 0);
    ok("and what was typed stays, the field not taking the focus", truthy(c,
        EL("ssname") ".value==='syq'&&document.activeElement.id!=='ssname'"));
    RUN("window.__sv=syncFolderSaved;window.__sr=syncFolderRun;window.__push=0;syncFolderSaved=function(){return '/x'};syncFolderRun=function(){window.__push++};"
        EL("ssclose") ".click()");
    ok("Close closes it, and the shared folder gets the change", truthy(c, EL("ssheet") ".hidden&&window.__push===1"));
    RUN(SYNITEM("sypassword") ".click();" EL("ssclose") ".click()");
    ok("nothing changed, nothing sent", truthy(c, EL("ssheet") ".hidden&&window.__push===1"));
    RUN("syncFolderSaved=window.__sv;syncFolderRun=window.__sr;window.__p=0;"
        "fetch('/api/synonym?keys=sypassword&to=sylate',{method:'POST'}).then(function(){window.__p=1})");
    cdp_wait_bool(c, "window.__p===1", 5000);
    RUN(SYNITEM("sypassword") ".click()");
    ok("a change made elsewhere is in the sheet when it opens", cdp_wait_bool(c,
        SCHIPS "==='sylate|sypwd'&&" SYNROW("sypassword") "==='= sylate, sypwd'", 5000) == 0);
    /* an answer that comes late: to a closed sheet, to another tag's, to more typing */
#define LATE(js) "window.fetch=function(u,o){if((''+u).indexOf('/api/synonym?')!==0)return window.__of.call(window,u,o);" \
        "return new Promise(function(r){setTimeout(r,250)}).then(function(){return " js "})};"
    RUN("syncFolderSaved=function(){return '/x'};syncFolderRun=function(){window.__push++};window.__push=0;"
        LATE("window.__of.call(window,u,o)"));
    STYPE("syslow");
    RUN(EL("ssadd") ".click();" EL("ssclose") ".click()");
    ok("closed before the answer, the shared folder still gets the change", cdp_wait_bool(c,
        "window.__push===1&&" SYNROW("sypassword") "==='= sylate, sypwd, syslow'", 5000) == 0);
    RUN(SYNITEM("sypassword") ".click()");
    STYPE("syslow2");
    RUN(EL("ssadd") ".click();" EL("ssname") ".value='sytyped'");
    ok("what is typed during a save stays", cdp_wait_bool(c,
        SCHIPS ".indexOf('syslow2')>=0&&" EL("ssname") ".value==='sytyped'", 5000) == 0);
    RUN("window.__no=function(){return Promise.resolve(new Response('too many synonyms\\n',{status:400}))};" LATE("window.__no()"));
    STYPE("syno");
    RUN(EL("ssadd") ".click();closeSyn();" SYNITEM("sypass") ".click()");
    ok("a refusal for one tag's sheet is not shown in another's, and is said", cdp_wait_bool(c,
        EL("toast") ".firstChild.textContent==='At most 32 tags can be synonyms.'&&" EL("sshelp") ".hidden&&" SCHIPS "===''", 5000) == 0);
    STYPE("sylate");
    ok("the hint names who comes with a tag", truthy(c,
        EL("sshelp") ".textContent==='No item is tagged sylate yet. Its synonyms come too: sypassword, sypwd, syslow, syslow2.'"));
    RUN("closeSyn();window.fetch=window.__of;syncFolderSaved=window.__sv;syncFolderRun=window.__sr");
    /* the menu of a search has them too, and the search follows a change */
    RUN(EL("q") ".value='sypassword';setView('recall')");
    cdp_wait_bool(c, "!!" EL("synline") "&&!" EL("grpw") ".hidden", 5000);
    RUN(EL("grpbtn") ".click();" EL("grpsyn") ".click()");
    ok("the menu of a search for one tag opens its synonyms", cdp_wait_bool(c,
        EL("grpsyn") ".textContent==='Synonyms of sypassword'&&!" EL("ssheet") ".hidden&&" EL("sstitle") ".textContent==='Synonyms of sypassword'", 3000) == 0);
    RUN("window.__p=0;(async function(){var w=function(n){return new Promise(function(r){setTimeout(r,n)})};"
        "for(var k of ['sylate','syslow','syslow2']){await w(450);[].filter.call(document.querySelectorAll('#sschips .chip'),function(x){return x.firstChild.textContent===k})[0].querySelector('button').click();"
        "while(" SCHIPS ".split('|').indexOf(k)>=0)await w(5)}" EL("ssclose") ".click();window.__p=1})()");
    ok("and the search under it follows the change", cdp_wait_bool(c,
        "window.__p===1&&!!" EL("synline") "&&" EL("synline") ".textContent==='Also the items tagged sypwd.'", 8000) == 0);
    RUN(EL("q") ".value='sypassword sybank';setView('recall')");
    ok("a search for two tags has no such entry", cdp_wait_bool(c, "rcQ==='sypassword sybank'&&" EL("grpsyn") ".hidden", 5000) == 0);
    /* names the engine files otherwise, and one JavaScript has a use for */
    RUN("window.__p=0;(async function(){var P={method:'POST'},put=function(k,v){return fetch('/api/put?keys='+encodeURIComponent(k),{method:'POST',body:v})};"
        "await put('sytcp/ip','sy-4');await put('synet','sy-5');await put('sytcp/ip synet','sy-6');await put('constructor','sy-7');await put('__proto__ syzz','sy-8');"
        "await fetch('/api/synonym?keys='+encodeURIComponent('sytcp/ip')+'&to=synet',P);window.__p=1})()");
    cdp_wait_bool(c, "window.__p===1", 5000);
    RUN(EL("q") ".value='sytcp/ip';setView('recall')");
    ok("a tag with a slash has its synonyms", cdp_wait_bool(c,
        "!!" EL("synline") "&&" EL("synline") ".textContent==='Also the items tagged synet.'", 5000) == 0);
    RUN("grpOpen()");
    ok("in the delete question too, and it is one tag with them", cdp_wait_bool(c,
        "!" EL("gsheet") ".hidden&&" EL("gsbody") ".textContent.indexOf('The 3 items found by sytcp/ip (also synet) are')===0&&" EL("gsmore") ".hidden", 5000) == 0);
    RUN(EL("gscancel") ".click();" EL("q") ".value='';setView('tags')");
    ok("tags named constructor and __proto__ are rows as any other", cdp_wait_bool(c,
        "view==='tags'&&!!" TAGROW("constructor") "&&!!" TAGROW("__proto__") "&&document.querySelectorAll('.tagrow').length===tgAll.length", 5000) == 0);
    /* renamed to its own synonym */
    RUN("openRename('sypassword')");
    RUN("var i=" EL("rsname") ";i.value='sypwd';i.dispatchEvent(new Event('input'))");
    ok("Rename tag says that the old name still finds them", truthy(c,
        EL("rshelp") ".textContent==='sypwd already has 1 item. The items tagged sypassword join them. A search for sypassword still finds its items.'"));
    RUN("closeRename();openRename('sypassword');var i=" EL("rsname") ";i.value='synew';i.dispatchEvent(new Event('input'));renameGo()");
    RUN("[].filter.call(document.querySelectorAll('.tagrow'),function(r){return r.querySelector('.taglink').textContent==='synew'})[0].querySelector('.tagsyn').click()");
    ok("renamed, a tap beside the name searches the new one too", cdp_wait_bool(c, "view==='recall'&&" EL("q") ".value==='synew'", 5000) == 0);
    RUN("delFlush()");
    RUN(EL("q") ".value='sypass';setView('recall')");
    ok("and that tag finds its own items again", cdp_wait_bool(c,
        EL("out") ".innerText.indexOf('sy-1')>=0&&" EL("out") ".innerText.indexOf('sy-2')<0", 5000) == 0);
    RUN(EL("q") ".value='';setView('timeline')");

    /* the first-run screen carries "Import bookmarks", and it opens the same
     * file picker as the Sync sheet's button (the seeded index never shows that
     * screen, so its markup is rendered aside and clicked) */
    ok("the empty start screen offers Import bookmarks", cdp_wait_bool(c,
        "(function(){var n=0,f=document.getElementById('filelinks'),d=document.createElement('div');"
        "f.click=function(){n++};d.innerHTML=emptyCTA;document.body.appendChild(d);"
        "var b=d.querySelector('#emptylinks'),t=b?b.textContent:'';if(b)b.click();"
        "d.remove();delete f.click;return n===1&&t==='Import bookmarks'})()", 3000) == 0);

    cdp_close(c);
    printf("cdp: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
