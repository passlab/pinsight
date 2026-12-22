TRACE_LOCATION=traces
SESSION := pthread_yield_suspend-tracing-session

default: 
	gcc -o pthread_yield_suspend pthread_yield_suspend.c -llttng-ust -ldl -I. -lpthread -lm

test: default
	# Create a userspace session.
	lttng create ${SESSION} --output="${TRACE_LOCATION}"
	# Create and enable event rules.
	lttng enable-event --userspace -s ${SESSION} yield_suspend:'*'
	# Start LTTng tracing.
	lttng start ${SESSION}
	# Run instrumented code.
	./pthread_yield_suspend
	# Stop LTTng tracing.
	lttng destroy ${SESSION}

clean:
	rm -rf pthread_yield_suspend ${TRACE_LOCATION}
