" SPDX-License-Identifier: GPL-2.0-or-later
" Copyright (c) 2026 Tunix contributors

" Exercise Vim's upstream PTY/job/channel paths against the native services.
set nocompatible nomore

function! s:WaitText(buf, text) abort
  let start = reltime()
  while 1
    call term_wait(a:buf, 10)
    let screen = join(map(range(1, term_getsize(a:buf)[0]),
          \ 'term_getline(a:buf, v:val)'), "\n")
    if stridx(screen, a:text) >= 0 | return | endif
    if reltimefloat(reltime(start)) > 5
      throw 'PTY timeout: ' . a:text . ' screen=' . screen
    endif
  endwhile
endfunction

function! s:WaitExit(buf, job) abort
  let start = reltime()
  while job_status(a:job) ==# 'run'
    call term_wait(a:buf, 10)
    if reltimefloat(reltime(start)) > 5 | throw 'PTY exit timeout' | endif
  endwhile
  call assert_equal('dead', job_status(a:job))
  call term_wait(a:buf, 20)
endfunction

try
  call assert_true(has('terminal'))
  call assert_true(has('channel'))
  call assert_true(has('job'))
  " Keep two live terminals to detect accidental console/shared line state.
  let terminals = []
  for i in range(2)
    let buf = term_start(['/usr/bin/vim-smoke', 'pty-child'],
          \ {'hidden': 1, 'term_rows': 8, 'term_cols': 40})
    if buf <= 0 | throw 'term_start failed' | endif
    call add(terminals, buf)
    call s:WaitText(buf, 'Vim-PTY-ready 8x40')
  endfor
  let buf = terminals[0]
  let job = term_getjob(buf)
  call term_sendkeys(buf, "ping\<CR>")
  call s:WaitText(buf, 'Vim-PTY-pong')
  call term_setsize(buf, 12, 50)
  call assert_equal([12, 50], term_getsize(buf))
  call term_sendkeys(buf, "size\<CR>")
  call s:WaitText(buf, 'Vim-PTY-size 12x50')
  call assert_equal([8, 40], term_getsize(terminals[1]))
  call term_sendkeys(buf, "quit\<CR>")
  call s:WaitExit(buf, job)
  call assert_equal(7, job_info(job).exitval)
  call s:WaitText(buf, 'Vim-PTY-tail-complete')
  execute 'bwipe! ' . buf
  let buf = terminals[1]
  let job = term_getjob(buf)
  call term_sendkeys(buf, "\<C-C>")
  call s:WaitExit(buf, job)
  execute 'bwipe! ' . buf

  " ZLE must also load the xterm entry for the normal disk shell inside Vim.
  let buf = term_start(['/usr/bin/zsh', '-f'],
        \ {'hidden': 1, 'env': {'PS1': 'vim-zsh> '}})
  if buf <= 0 | throw 'Zsh term_start failed' | endif
  let job = term_getjob(buf)
  call s:WaitText(buf, 'vim-zsh> ')
  call term_sendkeys(buf, "printf 'Vim-Zsh-%s\\n' terminal-ok\<CR>")
  call s:WaitText(buf, 'Vim-Zsh-terminal-ok')
  call term_sendkeys(buf, "exit\<CR>")
  call s:WaitExit(buf, job)
  call assert_equal(0, job_info(job).exitval)
  execute 'bwipe! ' . buf

  " Pipe jobs share the newly enabled channel event loop, without a PTY.
  let output = '/home/vim-channel.txt'
  let job = job_start(['/bin/sh', '-c', 'read line; printf "pipe:%s\n" "$line"'],
        \ {'out_io': 'file', 'out_name': output})
  call assert_equal('run', job_status(job))
  call ch_sendraw(job_getchannel(job), "channel-ok\n")
  call ch_close_in(job_getchannel(job))
  let start = reltime()
  while job_status(job) ==# 'run'
    sleep 10m
    if reltimefloat(reltime(start)) > 5 | throw 'Pipe job timeout' | endif
  endwhile
  call assert_equal(0, job_info(job).exitval)
  call assert_equal(['pipe:channel-ok'], readfile(output))
  " This excluded transport must fail rather than pretend to connect.
  call assert_equal('fail', ch_status(ch_open('unix:/home/unimplemented.sock')))
catch
  call add(v:errors, v:exception . ' at ' . v:throwpoint)
endtry
call writefile(v:errors, '/home/vim-errors')
if !empty(v:errors) | cquit 75 | endif
qa!
