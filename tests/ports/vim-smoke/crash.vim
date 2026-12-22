" SPDX-License-Identifier: GPL-2.0-or-later
" Copyright (c) 2026 Tunix contributors

set nocompatible nomore updatecount=1
edit /home/vim-recover.txt
call setline(1, ['original saved line'])
write!
call setline(1, ['unsaved recovered line', 'second recovered line'])
preserve
call writefile(['ready'], '/home/vim-preserved')
sleep 100
cquit 76
