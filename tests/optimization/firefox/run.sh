#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
# Keep inputs local and distinct from the qualification and timing pages.
export HOME="$PWD" LANG=C.UTF-8 XDG_RUNTIME_DIR="$PWD" TMPDIR="$PWD" MOZ_HEADLESS=1
mkdir browser
# Let the parent run its destructors and write its counters. Child domains
# retain the normal private filesystem and early exit policy.
echo 'user_pref("toolkit.shutdown.fastShutdownStage", 0);' > browser/user.js
cat > index.html <<'HTML'
<!DOCTYPE html><meta charset=utf-8>
<style>
body{font:16px sans-serif;color:#242a39;background:#f5f9ff}
main{display:grid;grid-template-columns:2fr 3fr;gap:12px}
article{padding:1em;border-radius:7px;box-shadow:0 2px 7px #5676}
</style>
<header>Local documents · こんにちは · مرحبا</header>
<svg viewBox="0 0 400 20"><path fill="#89f" d="M0 20Q80 -18 200 14T400 6V20Z"/></svg>
<canvas width="480" height="160"></canvas><main></main>
<script>
const ctx = document.querySelector("canvas").getContext("2d");
for(let i=0;i<160;i++){
 ctx.fillStyle="hsl("+i*2+" 65% 50%)";
 ctx.fillRect(i*3,160,2,-(60+50*Math.sin(i/18)));
}
const cards=document.querySelector("main");
for (let i=0;i<120;i++){
 const article=document.createElement("article");
 article.innerHTML="<h2>Entry "+i+"</h2><p>Text, punctuation and a <a href='#'>link</a>.</p>";
 cards.appendChild(article);
}
</script>
HTML
for width in 1024 1366; do
    /usr/lib/firefox-esr/firefox -no-remote -profile "$PWD/browser" --headless \
        --screenshot "$PWD/page.png" --window-size "$width,768" "file://$PWD/index.html"
    test -s page.png
    rm page.png
done
# Train the standalone JS engine on parsing, startup, higher tiers, GC,
# containers and async jobs. This doesn't grant worker access to guest files.
cat > exercise.js <<'JS'
const rows=Array.from({length:800}, (_,id)=>({id, name:"Entry"+id, cost:id%13}));
const data=JSON.stringify(rows);
let table=new Map();
for (let iteration=0; iteration<150; iteration++){
 let values=JSON.parse(data).filter(x=>/Entry\d+/.test(x.name));
 values.sort((a,b)=>b.cost-a.cost);
 for(const x of values)table.set(x.name,(table.get(x.name)||0)+x.cost);
 if(iteration%25==0) gc();
}
assertEq(table.size,800);
assertEq(table.get("Entry15"),300);
Promise.all([...table.keys()].map(x=>Promise.resolve(x))).then(x=>assertEq(x.length,800));
JS
/usr/lib/firefox-esr-tests/js exercise.js
/usr/lib/firefox-esr-tests/js --no-ion exercise.js
