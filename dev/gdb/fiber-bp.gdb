set pagination off
set confirm off
set print thread-events off
break f_710146df50
commands
silent
printf "\n=== FIBER HELPER HIT ===\n"
bt 14
continue
end
run
kill
quit
