#!/bin/sh
export TERM=foot
export PS1='\[\033[38;2;216;180;119m\]\w > \[\033[0m\]'
exec /bin/bash --noprofile --norc -i
