" SPDX-License-Identifier: GPL-2.0-or-later
" Copyright (c) 2026 Tunix contributors

set nomore
call assert_equal(['unsaved recovered line', 'second recovered line'], getline(1, '$'))
call writefile(v:errors, '/home/vim-errors')
if !empty(v:errors) | cquit 75 | endif
write! /home/vim-recovered.txt
qa!
