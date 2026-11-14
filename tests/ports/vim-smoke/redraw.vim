let start = reltime()
for frame in range(1, 40)
  redraw!
endfor
call writefile([reltimestr(reltime(start))], '/home/vim-redraw-seconds')
