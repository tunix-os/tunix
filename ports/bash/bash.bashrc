# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

[[ $- == *i* ]] || return

# Readline excludes the escapes between \[ and \] from its cursor position.
PS1='\[\e[1;32m\]\u@\h\[\e[0;37m\]:\[\e[1;36m\]${PWD}\[\e[0;37m\]$ '
[[ $TERM == tunix ]] && export COLORTERM=${COLORTERM:-tunix}
[[ -x /usr/bin/ls ]] && alias ls='ls --color=auto'
alias u='cd ..'
shopt -s histappend
