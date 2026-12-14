let s = ""; for (let i = 0; i < 300; i++) s += String.fromCharCode(i % 256);
s.split("").reverse().join("").replace(/[a-z]+/g, m => m.toUpperCase());
"abc".padStart(10, "-").at(-1); /(\d+)-(?<y>\d+)/.exec("12-34").groups.y;
encodeURIComponent("é😀"); "ß".localeCompare("ss");
