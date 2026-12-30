#pragma once

// What every page starts from (the rendering section of the HTML standard).

namespace fbx::xweb::detail {

inline constexpr const char* kUserAgentStyle = R"css(
html, address, blockquote, body, center, dialog, div, figure, figcaption, footer, form, header, hr, legend, listing,
main, p, plaintext, pre, search, xmp, article, aside, h1, h2, h3, h4, h5, h6, hgroup, nav, section, dir, dd, dl, dt,
menu, ol, ul, details, summary, fieldset, optgroup, marquee { display: block; }
table { display: table; border-spacing: 2px; border-collapse: separate; box-sizing: border-box; }
caption { display: table-caption; text-align: center; }
thead, tbody, tfoot { display: table-row-group; vertical-align: middle; }
tr { display: table-row; vertical-align: inherit; }
col, colgroup { display: table-column; }
td, th { display: table-cell; padding: 1px; vertical-align: inherit; }
th { font-weight: bold; text-align: center; }
head, link, meta, script, style, title, template, area, base, basefont, datalist, noembed, noframes, param, rp,
source, track, option, dialog:not([open]), [hidden] { display: none; }
slot { display: contents; }
[dir=rtl i] { direction: rtl; }
[dir=ltr i] { direction: ltr; }
dialog { position: absolute; inset-inline: 0; width: fit-content; height: fit-content; margin: auto; border: solid; padding: 1em;
         color: black; background-color: white; }
dialog:modal { position: fixed; inset-block: 0; max-width: calc(100% - 6px - 2em); max-height: calc(100% - 6px - 2em);
               overflow: auto; z-index: 2147483647; }
:fullscreen:not(:root) { position: fixed !important; inset: 0 !important; margin: 0 !important; box-sizing: border-box !important;
    min-width: 0 !important; max-width: none !important; min-height: 0 !important; max-height: none !important; width: 100% !important;
    height: 100% !important; transform: none !important; object-fit: contain; }
iframe:fullscreen { border: none !important; padding: 0 !important; }
:-webkit-full-screen-ancestor:not(:root) { opacity: 1 !important; transform: none !important; translate: none !important;
    rotate: none !important; scale: none !important; filter: none !important; backdrop-filter: none !important; perspective: none !important;
    clip-path: none !important; mask: none !important; contain: none !important; container-type: normal !important; will-change: auto !important;
    content-visibility: visible !important; mix-blend-mode: normal !important; animation: none !important; transition: none !important; }
[popover]:not(:popover-open) { display: none; }
[popover] { position: fixed; inset: 0; width: fit-content; height: fit-content; margin: auto; border: solid; padding: 0.25em;
            overflow: auto; color: black; background-color: white; }
q { -fbx-quoted: 1; }
q::before { content: open-quote; }
q::after { content: close-quote; }
li { display: list-item; }
details > summary:first-of-type { display: list-item; list-style-type: disclosure-closed; }
details[open] > summary:first-of-type { list-style-type: disclosure-open; }
html { color: black; }
body { margin: 8px; }
address, cite, dfn, em, i, var { font-style: italic; }
b, strong { font-weight: bold; }
blockquote, figure { margin: 1em 40px; }
center { text-align: -webkit-center; }
code, kbd, listing, plaintext, pre, samp, tt, xmp { font-family: monospace; }
dd { margin-left: 40px; }
dir, dl, listing, menu, ol, p, plaintext, pre, ul, xmp { margin-top: 1em; margin-bottom: 1em; }
dir dir, dir dl, dir menu, dir ol, dir ul, dl dir, dl dl, dl menu, dl ol, dl ul, menu dir, menu dl, menu menu, menu ol,
menu ul, ol dir, ol dl, ol menu, ol ol, ol ul, ul dir, ul dl, ul menu, ul ol, ul ul { margin-top: 0; margin-bottom: 0; }
dir, menu, ol, ul { padding-left: 40px; }
ol { list-style-type: decimal; }
ul { list-style-type: disc; }
ul ul, ol ul, menu ul, dir ul { list-style-type: circle; }
ul ul ul, ul ol ul, ol ul ul, ol ol ul { list-style-type: square; }
h1 { font-size: 2em; margin-top: 0.67em; margin-bottom: 0.67em; font-weight: bold; }
h2 { font-size: 1.5em; margin-top: 0.83em; margin-bottom: 0.83em; font-weight: bold; }
h3 { font-size: 1.17em; margin-top: 1em; margin-bottom: 1em; font-weight: bold; }
h4 { font-size: 1em; margin-top: 1.33em; margin-bottom: 1.33em; font-weight: bold; }
h5 { font-size: 0.83em; margin-top: 1.67em; margin-bottom: 1.67em; font-weight: bold; }
h6 { font-size: 0.67em; margin-top: 2.33em; margin-bottom: 2.33em; font-weight: bold; }
hr { border: 1px inset gray; margin: 0.5em auto; }
listing, plaintext, pre, xmp { white-space: pre; }
small { font-size: smaller; }
big { font-size: larger; }
sub, sup { font-size: smaller; }
sub { vertical-align: sub; }
sup { vertical-align: super; }
img { vertical-align: baseline; }
s, strike, del { text-decoration: line-through; }
u, ins { text-decoration: underline; }
a:link { color: #0000EE; text-decoration: underline; }
a:link, area, input, textarea, select, button, summary { cursor: auto; }
mark { background-color: yellow; color: black; }
nobr { white-space: nowrap; }
img, video, canvas, iframe, embed, object, svg { display: inline-block; }
video { object-fit: contain; }
input, textarea, select, button { display: inline-block; font: 13.3333px sans-serif; line-height: normal; text-align: start; text-indent: 0; text-transform: none; white-space: normal; letter-spacing: normal; }
textarea { white-space: pre-wrap; font-family: monospace; }
input { border: 2px inset gray; padding: 1px 2px; background-color: white; }
textarea { border: 1px solid gray; padding: 2px; background-color: white; }
select { border: 1px solid gray; padding: 0; background-color: white; box-sizing: border-box; }
input[type=checkbox], input[type=radio] { border: none; padding: 0; margin: 3px 3px 3px 4px; background-color: transparent; }
input[type=radio] { margin: 3px 3px 0 5px; }
input[type=submit], input[type=reset], input[type=button] { padding: 1px 6px; border: 2px outset gray; background-color: #efefef; color: black; box-sizing: border-box; text-align: center; }
button { border: 2px outset gray; padding: 1px 6px; background-color: #efefef; color: black; box-sizing: border-box; text-align: center; }
fieldset { margin-left: 2px; margin-right: 2px; padding: 0.35em 0.75em 0.625em; border: 2px groove gray; }
input[type=range i] { border: none; padding: 0; margin: 2px; background-color: transparent; }
input[type=color i] { border: 1px solid #767676; padding: 1px 2px; background-color: #efefef; box-sizing: border-box; }
input[type=file i] { border: none; padding: 0; background-color: transparent; }
input[type=hidden i] { display: none !important; }
)css";

// A page with no doctype: what old pages were written against.
inline constexpr const char* kQuirksStyle = R"css(
table { font-weight: initial; font-style: initial; font-size: initial; line-height: initial; white-space: initial; text-align: initial; }
form { margin-block-end: 1em; }
img[align=left i] { margin-right: 3px; }
img[align=right i] { margin-left: 3px; }
)css";

}  // namespace fbx::xweb::detail
