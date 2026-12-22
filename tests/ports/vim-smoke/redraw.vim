" SPDX-License-Identifier: GPL-2.0-or-later
" Copyright (c) 2026 Tunix contributors

let start = reltime()
for frame in range(1, 40)
  redraw!
endfor
call writefile([reltimestr(reltime(start))], '/home/vim-redraw-seconds')
