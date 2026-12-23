-- Deterministic Lua workload for the AArch64 compiler corpus.
local n = tonumber(arg[1]) or 2
local a = {}
for i = 1, 20000 do
  a[i] = {key = (i * 7877) % 100000, sum = i % 233, text = "row-" .. (i % 31)}
end
local acc = 0
for k = 1, n do
  for i = 1, #a do
    local j = (i * 977 + k * 31) % #a + 1
    local r = a[j]
    acc = acc + r.sum + #r.text
  end
  table.sort(a, function(x, y) return (x.key + k) % 100000 < (y.key + k) % 100000 end)
  acc = acc + a[1].key
end
print(acc)
