FlatLoadout = {}

local shortcuts = "1234567890"
local items = {}
local selected = {}
local groups = {
	human_buy = {
		{ "weapons", "armouryBuyList", "weapons" },
		{ "upgrades", "armouryBuyList", "upgrades" },
	},
	alien_evo = {
		{ "evolutions", "alienEvolveList", "default" },
	},
}

local function Escape(value)
	return (value:gsub("&", "&amp;"):gsub("<", "&lt;"):gsub(">", "&gt;"):gsub('"', "&quot;"))
end

local function Label(text)
	return "<translate>" .. text .. "</translate>"
end

local function Status(document, availability)
	if availability == "active" then
		return Label(document.id == "alien_evo" and "Current form" or "Owned · Select to sell")
	elseif availability == "locked" then
		return Label("Locked")
	elseif availability == "expensive" then
		return Label(document.id == "alien_evo" and "Not enough morph points" or "Not enough credits")
	elseif availability == "overmindfar" then
		return Label("Return closer to your base")
	end
	return Label(document.id == "alien_evo" and "Select to evolve" or "Select to buy")
end

function FlatLoadout.Inspect(document, index)
	local item = items[document.id][index]
	if not item then return end
	selected[document.id] = item.name
	document:GetElementById("itemName").inner_rml = Escape(item.row[2])
	document:GetElementById("itemStatus").inner_rml = Status(document, item.row[5])
	document:GetElementById("itemPrice").inner_rml = Escape(item.row[4]) .. " " ..
		Label(document.id == "alien_evo" and "morph points" or "credits")
	document:GetElementById("itemDescription").inner_rml = Escape(item.row[3])
	local stats = document:GetElementById("weaponStats")
	if stats then
		stats.style.display = item.group[1] == "weapons" and "block" or "none"
		for offset, id in ipairs({ "damage", "range", "rate" }) do
			document:GetElementById(id).style.width = (tonumber(item.row[offset + 6]) or 0) .. "%"
		end
	end
end

function FlatLoadout.Activate(document, index)
	local item = items[document.id][index]
	if not item then return end
	FlatLoadout.Inspect(document, index)
	local source, tab = item.group[2], item.group[3]
	CDataSource.Build(source, tab)
	for _, row in ipairs(CDataSource.Read(source, tab, "cmdName,availability,visible")) do
		if row[1] == item.name then
			if document.id == "alien_evo" then
				if row[2] == "available" and row[3] == "true" then
					Cmd.exec("class " .. row[1])
					Events.pushcmd("hide alien_evo")
				end
			elseif row[2] == "available" then
				Cmd.exec("buy +" .. row[1])
			elseif row[2] == "active" then
				Cmd.exec("sell " .. row[1])
			end
			return
		end
	end
end

function FlatLoadout.Refresh(document)
	local id = document.id
	local menuItems = {}
	local inspected
	items[id] = menuItems
	for _, group in ipairs(groups[id]) do
		local source, tab = group[2], group[3]
		CDataSource.Build(source, tab)
		local fields = "icon,name,description,price,availability,cmdName"
		if id == "alien_evo" then
			fields = fields .. ",visible"
		elseif tab == "weapons" then
			fields = fields .. ",damage,range,rate"
		end
		local cards = {}
		for _, row in ipairs(CDataSource.Read(source, tab, fields)) do
			if id ~= "alien_evo" or row[7] == "true" then
				local index = #menuItems + 1
				menuItems[index] = { row = row, name = row[6], group = group }
				if selected[id] == row[6] then inspected = index end
				local shortcut = shortcuts:sub(index, index)
				local hint = shortcut ~= "" and '<span class="key">' .. shortcut .. '</span>' or ""
				cards[#cards + 1] = string.format([[
					<div class="slot"><button class="card %s" onclick="FlatLoadout.Activate(document, %d)"
						onmouseover="FlatLoadout.Inspect(document, %d)" onfocus="FlatLoadout.Inspect(document, %d)">
						<span class="icon-ring"></span><img src="/%s" />%s%s
						<div class="name">%s</div><div class="price">%s</div>
					</button></div>]], row[5], index, index, index, Escape(row[1]),
					hint, AvailabilityIcon(row[5]), Escape(row[2]), Escape(row[4]))
			end
		end
		document:GetElementById(group[1]).inner_rml = table.concat(cards)
	end
	if #menuItems > 0 then
		FlatLoadout.Inspect(document, inspected or 1)
	else
		for _, element in ipairs({ "itemName", "itemPrice", "itemStatus", "itemDescription" }) do
			document:GetElementById(element).inner_rml = ""
		end
		local stats = document:GetElementById("weaponStats")
		if stats then stats.style.display = "none" end
	end
end

function FlatLoadout.Open(document, event)
	CloseOtherCirclemenus(event)
	selected[document.id] = nil
	FlatLoadout.Refresh(document)
end

function FlatLoadout.Key(document, event)
	local key = event.parameters.key_identifier
	local keys = rmlui.key_identifier
	for index = 1, math.min(#(items[document.id] or {}), #shortcuts) do
		local shortcut = shortcuts:sub(index, index)
		if key == keys[shortcut] then
			FlatLoadout.Activate(document, index)
			event:StopPropagation()
			return
		end
	end
	detectEscape(event, document)
end
