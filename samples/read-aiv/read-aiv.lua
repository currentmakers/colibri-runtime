do
    local next_time = 0
    local state = 0
    local input = {0,0,0,0}
    local subscription1 = 0
    local subscription2 = 0
    local subscription3 = 0
    local subscription4 = 0
    local subscription5 = 0
    local rgb = events.RGB_SET
    local aiv = 3    -- The Colibri AIV is in slot IO3
    local mv = events.MEASURED_VALUE
    local tick = events.TIME_PERIOD

    function event (event_type, event_parameter, value, slot)
        if event_type == tick then
          if next_time < value then
            publish(rgb, 0, -state)
            state = (state + 1) % 8
            next_time = value + 1000
            inp = "IN1=" .. input[1] .. " V"
            print(inp)
            inp = "IN2=" .. input[2] .. " V"
            print(inp)
            inp = "IN3=" .. input[3] .. " V"
            print(inp)
            inp = "IN4=" .. input[4] .. " V"
            print(inp)
          end
        end
        if event_type == mv then
            input[event_parameter] = value
        end
    end

    publish(rgb, 0, 0x04)
    subscription1 = subscribe(mv, 1, aiv)
    subscription2 = subscribe(mv, 2, aiv)
    subscription3 = subscribe(mv, 3, aiv)
    subscription4 = subscribe(mv, 4, aiv)
    subscription5 = subscribe(tick,100)
end
