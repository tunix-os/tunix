" SPDX-License-Identifier: GPL-2.0-or-later
" Copyright (c) 2026 Tunix contributors

set nocompatible nomore
try
  edit /home/vim-large.txt
  call assert_equal(50000, line('$'))
  %s/alpha/omega/g
  write
  call assert_equal('row 49999 omega beta gamma: native Tunix editing', getline('$'))
catch
  call add(v:errors, v:exception . ' at ' . v:throwpoint)
endtry
call writefile(v:errors, '/home/vim-errors')
if !empty(v:errors) | cquit 75 | endif
qa!
