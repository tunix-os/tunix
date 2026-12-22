vim9script
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

var values: list<number> = [1, 2, 3, 4]
assert_equal(10, values->reduce((a, b) => a + b, 0))
var text = 'native Vim9'
assert_match('Vim9$', text)
writefile(v:errors, '/home/vim-errors')
if !empty(v:errors)
  cquit 75
endif
qa!
