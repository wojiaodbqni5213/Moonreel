// Synthetic TJS2/krkr host regressions. This harness uses no game directories or assets.
#include <cstdio>
#include <string>
#include <vector>

#include "vgemu/krkr_host.h"
#include "vgemu/kag_parser.h"

using namespace vgemu;
using namespace vgemu::tjs2;

static int run_synthetic_tests() {
    KrkrHost host;
    std::string err;
    if (!host.init(".", {}, &err)) {
        std::fprintf(stderr, "FAIL host init: %s\n", err.c_str());
        return 1;
    }

    Vm& vm = host.vm();
    int passed = 0;
    auto expect_equal = [&passed](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.size() < 3 || a[1].asString() != a[2].asString()) {
            const std::string label = a.empty() ? "unnamed" : a[0].asString();
            const std::string got = a.size() > 1 ? a[1].asString() : "<missing>";
            const std::string want = a.size() > 2 ? a[2].asString() : "<missing>";
            v.raise(label + ": expected [" + want + "], got [" + got + "]");
        }
        ++passed;
        return Value::void_();
    };
    vm.set_global("expectEq", vm.make_native_value("expectEq", expect_equal));

    const char* source = R"TJS(
function check(label, actual, expected) { expectEq(label, actual, expected); }

// Core builtins and UTF-8 indexing.
var values = [];
values.unshift(1);
values.unshift(2, 3);
check("Array.unshift", values.join(","), "2,3,1");
values.push(4, 5);
check("Array count/push", values.count, 5);
check("Array find", values.find(4), 3);
check("Array pop", values.pop(), 5);
values.reverse();
check("Array reverse", values.join(","), "4,1,3,2");
values.shift();
check("Array shift", values.join(","), "1,3,2");
var dict = %[];
dict.alpha = 7;
dict["beta"] = 9;
var dictCopy = %[];
dictCopy.assign(dict);
check("Dictionary properties/count", dict.alpha + dict.beta + dict.count, 18);
dictCopy.erase("beta");
check("Dictionary assign/erase", dictCopy.count + dictCopy.alpha, 8);
check("String substring", "A中B".substring(1, 2), "中");
check("String index", "A中B"[1], "中");
check("String case/trim", " AbC ".trim().toUpperCase(), "ABC");
check("String split", "a,b,c".split(",").join("/"), "a/b/c");
check("Math", Math.max(2, 8), 8);
var rng1 = new Math.RandomGenerator();
var rng2 = new Math.RandomGenerator();
rng1.randomize(123);
rng2.randomize(123);
check("RandomGenerator", rng1.random32(), rng2.random32());
check("Date epoch", (new Date(0)).getTime(), 0);
check("Date string", (new Date(0)).toString().length > 0, 1);
check("RegExp", (new RegExp("ab", "i")).test("AB"), 1);
var match = (new RegExp("(b)(c)")).exec("abcd");
check("RegExp captures/index", match[1] + match[2] + match.index, "bc1");

// Closures, this binding, inheritance, and super dispatch.
function makeCounter(start) {
    var n = start;
    return function(step) { n += step; return n; };
}
var counter = makeCounter(4);
check("closure 1", counter(3), 7);
check("closure 2", counter(2), 9);
class Parent {
    var n = 2;
    function value() { return n; }
}
class Child extends Parent {
    function value() { return super.value() + 5; }
}
var child = new Child();
check("super and this", child.value(), 7);

// Getter/setter, with lookup, incontextof, and argument expansion.
class Box {
    var stored = 0;
    property amount {
        getter { return stored; }
        setter(v) { stored = v; }
    }
}
var box = new Box();
box.amount = 12;
check("getter/setter", box.amount, 12);
// TJS2 `with`: only the `.name` shorthand reads/writes the with object; bare identifiers
// resolve through the this-proxy (local -> this -> global), not through `with`.
with (dict) { .alpha = .alpha + 1; }
check("with dot shorthand assignment", dict.alpha, 8);
var methodContext = %[];
methodContext.base = 10;
var contextual = (function(v) { return this.base + v; } incontextof methodContext);
check("incontextof", contextual(5), 15);
function joinArgs(args*) { return args.join(":"); }
check("variadic args", joinArgs(2, 4, 6), "2:4:6");
var spread = [3, 5];
check("array spread", joinArgs(spread*), "3:5");
var forwarded;
function captureForwarded(a, b) { forwarded = a + b; }
function forwardCurrent(*) { captureForwarded(...); }
forwardCurrent(9, 4);
check("ellipsis omitted args", forwarded, 13);
// 裸 `*` 实参只展开命名参数之后的未命名实参（KAG 的 callHook(tag, *) / func(*)）。
function unnamedFirst(a) { return a; }
function forwardUnnamed(tag, *) { return unnamedFirst(*); }
check("bare asterisk forwards unnamed args only", forwardUnnamed("ignoredTag", 42), 42);
function forwardAllViaBareStar(*) { return unnamedFirst(*); }
check("bare asterisk without named star forwards all", forwardAllViaBareStar(77), 77);

// catch/finally, rethrow, and exceptions thrown by a finally block.
var caught = "", finalized = 0, rethrown = "";
try { throw new Exception("synthetic"); }
catch (e) { caught = e.message; }
finally { finalized = finalized + 1; }
check("catch exception", caught, "synthetic");
check("finally", finalized, 1);
try { try { throw "inner"; } catch (e) { throw e; } }
catch (e) { rethrown = e; }
check("rethrow", rethrown, "inner");
try { try { } finally { throw "from finally"; } }
catch (e) { rethrown = e; }
check("finally throw", rethrown, "from finally");

// Deferred Timer and AsyncTrigger callbacks must retain their owner context.
class CallbackOwner {
    var count = 0;
    function onTimer() { count += 1; }
    function onAsync() { count += 10; }
    function onFunction() { count += 100; }
}
var owner = new CallbackOwner();
var timer = new Timer("onTimer", owner);
timer.setInterval(16);
timer.start();
var trigger = new AsyncTrigger("onAsync", owner);
trigger.trigger();
var ownerFunctionTimer = new Timer(function() { this.onFunction(); }, owner);
ownerFunctionTimer.setInterval(16);
ownerFunctionTimer.start();
var holderTimer = new Timer(function() { this.hits += 1000; });
holderTimer.setInterval(16);
holderTimer.start();
var callbackContext = %[];
callbackContext.hits = 0;
var boundAction = (function() { this.hits += 2000; } incontextof callbackContext);
var boundTimer = new Timer(boundAction);
boundTimer.setInterval(16);
boundTimer.start();

// R6 regressions: deferred per-instance member initializers; Timer subclass onTimer() dispatch.
class LateMemberInit {
    var value = lateInitHelper();
    var list = [];
    function LateMemberInit() { value += 1; list.add("ctor"); }
}
function lateInitHelper() { return 41; }
var lateA = new LateMemberInit();
var lateB = new LateMemberInit();
lateA.value += 5;
check("member init deferred to construction", lateA.value + lateB.value, 89);
check("member init fresh array per instance", lateA.list.count + lateA.list[0].length, 5);

class SyntheticOnceTimer extends Timer {
    var fired = 0;
    function SyntheticOnceTimer() { super.Timer(function(){}, ""); }
    function onTimer() { enabled = false; fired += 1; }
}
var onceTimer = new SyntheticOnceTimer();
onceTimer.interval = 16;
onceTimer.enabled = true;

// R7 regressions: TJS2 this-proxy identifier resolution (local -> this -> global) and the
// `.name` with-shorthand (GenericFlip.tjs `with (GenericFlip) { .Types = []; ... }` pattern).
class WithCtx {
    var x = 1;
    function bump(d) {
        with (d) {
            x = x + 10;          // bare x -> this.x (not d.x)
            .alpha = .alpha + 1; // `.name` -> with object d
        }
        return x;
    }
}
var wctx = new WithCtx();
var wdict = %[x: 999, alpha: 4];
check("with bare ident stays on this", wctx.bump(wdict), 11);
check("with does not shadow bare ident", wdict.x, 999);
check("with dot shorthand read/write", wdict.alpha, 5);

class FlipBase {
    function flipFrame() { return 7; }
}
with (FlipBase) {
    .Types = [];
    .Entries = %[];
    var self = FlipBase;
    .Entry = function(elm) { Types.unshift(elm.type); Entries[elm.type] = elm; } incontextof self;
    .Count = function() { return Types.count; } incontextof self;
}
FlipBase.Entry(%[type: "amovie", cls: 1]);
FlipBase.Entry(%[type: "mpg", cls: 2]);
check("static array via incontextof self", FlipBase.Types.join(","), "mpg,amovie");
check("static dictionary write", FlipBase.Entries["amovie"].cls, 1);
check("class usable after with block", FlipBase.Count(), 2);

var globalShared = null;
class ProxyOwner {
    var mine = 0;
    function ProxyOwner() { globalShared = "set-in-ctor"; mine = 1; }
    function write() { globalShared = "updated"; mine = 2; undeclaredHere = 5; return globalShared; }
    function readShared() { return globalShared; }
}
var po = new ProxyOwner();
check("ctor assignment goes to existing global", globalShared, "set-in-ctor");
check("method assignment goes to existing global", po.write(), "updated");
check("method bare read falls back to global", po.readShared(), "updated");
check("member assignment stays on this", po.mine, 2);
check("undeclared method assignment kept on this", po.undeclaredHere, 5);
check("global not polluted by undeclared method write", typeof global.undeclaredHere, "undefined");

// R7 extra: KAG EX (krkr2 scripts) syntax/semantics regressions.
var gi = 0;
gi = (const)[ 1, 2, (const)%[ "a", 10, "b", 20 ] ];
check("const inline array/dict", gi[0] + gi[1] + gi[2].a + gi[2].b, 33);
var d2 = %[ "k1", 5, "k2", 7 ];
check("dictionary comma pairs", d2.k1 + d2.k2, 12);
var lv = 1;
lv &&= 0; check("logical and assign", lv, 0);
lv = 0; lv ||= 1; check("logical or assign", lv, 1);
var idv = 7; idv \= 2; check("backslash assign", idv, 3);
var pf = 0; pf = 5 if (false); check("postfix if false", pf, 0);
pf = 5 if (true); check("postfix if true", pf, 5);
check("char code operator", #'A', 65);
check("char from code operator", $65 + "", "A");
var ev = ("function(x) { return x + 1; }")!;
check("eval operator returns function", ev(41), 42);
var who = "world";
check("interpolated string", @"hello ${who}!", "hello world!");
class RawPropHost {
    var v = 3;
    property val { getter { return v * 2; } setter(x) { v = x; } }
    function rawGet() { return &val; }
}
var rph = new RawPropHost();
var p1 = rph.rawGet();
check("raw property object type", p1 instanceof "Property", 1);
check("deref property getter", *p1, 6);
*p1 = 10;
check("deref property setter", rph.v, 10);
var pctx = (&rph.val incontextof rph);
check("incontextof property getter", *pctx, 20);
)TJS";

    try {
        vm.eval_script(source, "<synthetic-regressions>");

        // KAGParser uses only a synthetic in-memory scenario; callbacks are TJS owner methods.
        Value kag_owner = Value::object(vm.make_object("SyntheticKagOwner"));
        vm.set_property(kag_owner, "onScenarioLoad", vm.make_native_value("onScenarioLoad", [](Vm& v, const Value& tv, std::vector<Value>& a) {
            Value count = v.get_property(tv, "loadCount");
            v.set_property(tv, "loadCount", Value::integer(count.asInt() + 1));
            return a.empty() ? Value::str("") : Value::str("*start\r\n[if exp=1]\r\n[mark value=ok]\r\n[else]\r\n[mark value=bad]\r\n[endif]\r\n[emb exp=2+3]");
        }));
        vm.set_property(kag_owner, "onLabel", vm.make_native_value("onLabel", [](Vm& v, const Value& tv, std::vector<Value>&) {
            Value count = v.get_property(tv, "labelCount");
            v.set_property(tv, "labelCount", Value::integer(count.asInt() + 1));
            return Value::void_();
        }));
        KagParser parser(vm, kag_owner);
        parser.load_scenario("synthetic.ks");
        if (vm.get_property(kag_owner, "loadCount").asInt() != 1) {
            std::fprintf(stderr, "FAIL KAG onScenarioLoad owner callback\n");
            return 1;
        }
        ++passed;
        Value first = parser.get_next_tag();
        if (vm.get_property(first, "tagname").asString() == "r") first = parser.get_next_tag();
        if (vm.get_property(kag_owner, "labelCount").asInt() != 1) {
            std::fprintf(stderr, "FAIL KAG onLabel owner callback\n");
            return 1;
        }
        ++passed;
        if (!first.isObj() || vm.get_property(first, "tagname").asString() != "mark" ||
            vm.get_property(first, "value").asString() != "ok") {
            std::fprintf(stderr, "FAIL KAG condition/tag dispatch: tag=%s value=%s line=%s\n",
                         vm.get_property(first, "tagname").asString().c_str(),
                         vm.get_property(first, "value").asString().c_str(), parser.cur_line_str().c_str());
            return 1;
        }
        ++passed;
        Value saved = parser.store();
        KagParser restored(vm, kag_owner);
        restored.restore(saved);
        if (restored.storage_name() != "synthetic.ks") {
            std::fprintf(stderr, "FAIL KAG store/restore storage\n");
            return 1;
        }
        Value embedded = restored.get_next_tag();
        while (embedded.isObj() && vm.get_property(embedded, "tagname").asString() == "r") embedded = restored.get_next_tag();
        if (!embedded.isObj() || vm.get_property(embedded, "tagname").asString() != "ch" ||
            vm.get_property(embedded, "text").asString() != "5") {
            std::fprintf(stderr, "FAIL KAG restore cursor: tag=%s text=%s line=%s pos=%d\n",
                         vm.get_property(embedded, "tagname").asString().c_str(),
                         vm.get_property(embedded, "text").asString().c_str(), restored.cur_line_str().c_str(), restored.cur_pos());
            return 1;
        }
        ++passed;

        host.tick(16);  // AsyncTrigger fires on the next frame; timers schedule their first interval.
        host.tick(32);
        Value owner = vm.get_global("owner");
        Value count = vm.get_property(owner, "count");
        if (count.asInt() != 111) {
            std::fprintf(stderr, "FAIL deferred callback explicit owner context: expected 111, got %s\n%s", count.asString().c_str(), host.log_text().c_str());
            return 1;
        }
        ++passed;
        Value holder_timer = vm.get_global("holderTimer");
        if (vm.get_property(holder_timer, "hits").asInt() != 1000) {
            std::fprintf(stderr, "FAIL deferred callback holder context\n%s", host.log_text().c_str());
            return 1;
        }
        ++passed;
        Value callback_context = vm.get_global("callbackContext");
        if (vm.get_property(callback_context, "hits").asInt() != 2000) {
            std::fprintf(stderr, "FAIL deferred callback bound incontextof context: got=%s\n%s",
                         vm.get_property(callback_context, "hits").asString().c_str(), host.log_text().c_str());
            return 1;
        }
        ++passed;
        Value once_timer = vm.get_global("onceTimer");
        if (vm.get_property(once_timer, "fired").asInt() != 1 || vm.get_property(once_timer, "enabled").truthy()) {
            std::fprintf(stderr, "FAIL Timer subclass onTimer dispatch/one-shot cancel: fired=%s enabled=%s\n%s",
                         vm.get_property(once_timer, "fired").asString().c_str(),
                         vm.get_property(once_timer, "enabled").asString().c_str(), host.log_text().c_str());
            return 1;
        }
        ++passed;
    } catch (const ThrowSignal& ts) {
        std::fprintf(stderr, "FAIL TJS: %s\n%s", vm.last_error.c_str(), vm.stack_trace().c_str());
        (void)ts;
        return 1;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FAIL C++: %s\n", ex.what());
        return 1;
    }

    std::printf("PASS synthetic TJS2/krkr host regressions: %d checks\n", passed);
    return 0;
}

#ifdef _WIN32
int wmain() { return run_synthetic_tests(); }
#else
int main() { return run_synthetic_tests(); }
#endif
