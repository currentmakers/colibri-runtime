-- An analog output wired to an analog input: a Colibri AQV in slot IO6 and a
-- Colibri AIV in slot IO3, one wire from output 2 to input 1. Every second the
-- output goes up by 1 V, from 0 to 10 V, and what the input measures is printed.
do
    local aqv, aiv = 6, 3
    local output, input = 2, 1
    local volts = 0
    local measured = 0
    local next_time = 0

    function event (event_type, event_parameter, value, slot)
        if event_type == events.MEASURED_VALUE then
            measured = value
        elseif event_type == events.TIME_PERIOD and next_time < value then
            print("sent " .. volts .. " V, measured " .. measured .. " V")
            volts = (volts + 1) % 11
            publish(events.OUTPUT, output, volts, aqv)
            next_time = value + 1000
        end
    end

    publish(events.OUTPUT, output, volts, aqv)
    subscribe(events.MEASURED_VALUE, input, aiv)
    subscribe(events.TIME_PERIOD, 100)
end
