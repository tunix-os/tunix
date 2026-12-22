" SPDX-License-Identifier: GPL-2.0-or-later
" Copyright (c) 2026 Tunix contributors

set nocompatible nomore
try
  call assert_true(has('eval'))
  call assert_true(has('syntax'))
  call assert_true(has('persistent_undo'))
  call assert_false(has('gui_running'))
  call assert_true(has('terminal'))
  call assert_true(has('channel'))
  call assert_equal(str2nr($TUNIX_TEST_COLUMNS), &columns)
  call assert_equal(1.0, sin(0.0) + cos(0.0))
  call assert_equal(1024.0, pow(2.0, 10.0))
  call assert_equal(3.0, sqrt(9.0))
  call assert_equal(12, libcallnr('/usr/lib/vim-test.so', 'vim_test_length', 'hello'))
  enew
  call setline(1, ['alpha beta', 'third line'])
  file /home/vim-batch.c
  setlocal filetype=c
  syntax on
  call assert_equal('c', &syntax)
  %s/alpha/omega/g
  write!
  call assert_equal(['omega beta', 'third line'], readfile('/home/vim-batch.c'))
  split
  call assert_equal(2, winnr('$'))
  close
  set shell=/bin/sh
  read !printf 'shell-filter\n'
  call assert_true(index(getline(1, '$'), 'shell-filter') >= 0)
  help usr_01.txt
  call assert_equal('help', &buftype)
  call assert_match('usr_01.txt', expand('%:t'))
  helpclose
  new
  set undofile undodir=/home
  call setline(1, ['undo original'])
  write! /home/vim-undo.txt
  call setline(1, 'undo changed')
  write
  wundo! /home/vim-undo.data
  call assert_true(filereadable('/home/vim-undo.data'))
catch
  call add(v:errors, v:exception . ' at ' . v:throwpoint)
endtry
call writefile(v:errors, '/home/vim-errors')
if !empty(v:errors) | cquit 75 | endif
qa!
