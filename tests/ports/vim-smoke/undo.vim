" SPDX-License-Identifier: GPL-2.0-or-later
" Copyright (c) 2026 Tunix contributors

set nocompatible nomore
try
  edit /home/vim-undo.txt
  rundo /home/vim-undo.data
  undo
  call assert_notequal(['undo changed'], getline(1, '$'))
catch
  call add(v:errors, v:exception . ' at ' . v:throwpoint)
endtry
call writefile(v:errors, '/home/vim-errors')
if !empty(v:errors) | cquit 75 | endif
qa!
