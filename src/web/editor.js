"use strict";

const byId = id => document.getElementById(id);
const element = (tag, text, className) => {
	const node = document.createElement(tag);
	if (text !== undefined) node.textContent = text;
	if (className) node.className = className;
	return node;
};
const button = (label, fn, name) => {
	const node = element("button", label);
	node.type = "button";
	if (name) node.setAttribute("aria-label", name);
	node.addEventListener("click", fn);
	return node;
};
const settingTypes = ["bool", "i64", "u64", "f64", "text", "xml", "octets", "bits", "json"];
const groups = {core: "Logic", array: "Arrays", file: "Files", udp: "UDP",
	multicast: "Multicast", tak: "TAK", cot: "CoT", xml: "XML", json: "JSON", vmf: "VMF"};
const actions = new Map();
const cards = new Map();
let flow;
let selected;
let dirty = false;
let lastStatus;
const drafts = new Map();
const empty = () => ({format: "stream-pipeline/1", nodes: []});
const parse = text => JSON.parse(text, (_, value, context) =>
	typeof value === "number" && !Number.isSafeInteger(value) &&
	context && /^-?\d+$/.test(context.source) ? JSON.rawJSON(context.source) : value);
const pretty = value => JSON.stringify(value, null, 2);
const concrete = (type, card) => type.startsWith("$type") ?
	(card.settings?.type || "?") + type.slice(5) : type;
const cardDefinition = card => actions.get(card.action);
const cardById = id => flow.nodes.find(node => node.id === id);
const customName = card => typeof card?.label === "string" ? card.label : "";
const cardReference = (id, label) => label ? `${label} (${id})` : id;
const groupOf = name => name.split(".")[0];

function notice(text, error = false) {
	byId("notice").textContent = text;
	byId("notice").dataset.error = error;
}

function edit() {
	if (!dirty) notice("Unsaved changes");
	dirty = true;
}

async function api(path, method = "GET", data) {
	const options = method === "POST" ?
		{method, headers: {"Content-Type": "application/json"}, body: data ?? "{}"} : {};
	const response = await fetch("/api/" + path, options);
	const result = parse(await response.text());
	if (!response.ok) throw Error(result.message || "Request failed");
	return result;
}

function runClick(id, operation) {
	byId(id).addEventListener("click", async () => {
		try { await operation(); }
		catch (error) { notice(error.message, true); }
	});
}

function refreshPalette() {
	const search = byId("filter").value.toLowerCase();
	const sections = new Map();
	const palette = byId("palette");
	palette.replaceChildren();
	for (const action of actions.values()) {
		if (!(`${action.label} ${action.name}`.toLowerCase().includes(search))) continue;
		const group = groupOf(action.name);
		if (!sections.has(group)) {
			const section = element("section");
			section.append(element("h3", groups[group] || group));
			sections.set(group, section);
			palette.append(section);
		}
		sections.get(group).append(button(action.label, () => addCard(action)));
	}
}

function addCard(action) {
	const name = action.name.split(".").pop();
	let n = 1;
	while (flow.nodes.some(card => card.id === `${name}-${n}`)) ++n;
	const card = {id: `${name}-${n}`, action: action.name, settings: {}, inputs: {}};
	if (action.name === "vmf.layout") Object.assign(card.settings,
		{message_standard: "MIL-STD-6017B", elements: []});
	flow.nodes.push(card);
	selected = card.id;
	edit();
	render();
}

function cardDepth(card, memo, visited) {
	if (memo.has(card.id)) return memo.get(card.id);
	if (visited.has(card.id)) return 0;
	visited.add(card.id);
	let depth = 0;
	for (const binding of Object.values(card.inputs || {})) {
		const source = cardById(binding?.node);
		if (source) depth = Math.max(depth, cardDepth(source, memo, visited) + 1);
	}
	visited.delete(card.id);
	memo.set(card.id, depth);
	return depth;
}

function ports(card) {
	const output = [];
	for (const port of cardDefinition(card)?.inputs || []) {
		if (!port.indexed) {
			output.push(port);
		} else {
			const names = Object.keys(card.inputs || {}).filter(name => name.startsWith(port.name + "."));
			names.sort((a, b) => Number(a.split(".").pop()) - Number(b.split(".").pop()));
			for (const name of names) output.push({...port, name, family: port.name});
		}
	}
	return output;
}

function board() {
	const container = byId("cards");
	container.replaceChildren();
	cards.clear();
	byId("count").textContent = `${flow.nodes.length} cards`;
	if (!flow.nodes.length) container.append(element("p", "Add an action to begin."));
	const columns = new Map();
	const memo = new Map();
	for (const card of flow.nodes) {
		const depth = cardDepth(card, memo, new Set());
		if (!columns.has(depth)) columns.set(depth, element("div", undefined, "column"));
		const def = cardDefinition(card);
		const tile = button("", () => { selected = card.id; render(); },
			`Configure ${card.id}`);
		tile.className = "card";
		tile.dataset.selected = card.id === selected;
		tile.dataset.group = groupOf(card.action);
		tile.dataset.source = Boolean(def?.source);
		const name = customName(card);
		if (name) tile.setAttribute("aria-description", name);
		tile.append(element("b", name || def?.label || card.action), element("small", card.id));
		const anchors = {input: new Map(), output: new Map()};
		const known = new Set();
		for (const port of ports(card)) {
			const binding = card.inputs?.[port.name];
			const sourceName = binding?.node && (customName(cardById(binding.node)) || binding.node);
			const label = binding?.node ? `${port.name} ← ${sourceName}.${binding.output}` :
				`${port.name} · ${concrete(port.type, card)}`;
			const point = element("span", label, "port");
			point.dataset.input = port.name;
			if (binding?.node) point.title = `${binding.node}.${binding.output}`;
			if (binding) point.classList.add("bound");
			anchors.input.set(port.name, point); known.add(port.name);
			tile.append(point);
		}
		for (const name of Object.keys(card.inputs || {})) {
			if (known.has(name)) continue;
			const point = element("span", name, "port error");
			anchors.input.set(name, point);
			tile.append(point);
		}
		for (const port of def?.outputs || []) {
			const point = element("span", `${port.name} · ${concrete(port.type, card)} ∘`, "port output");
			anchors.output.set(port.name, point);
			tile.append(point);
		}
		cards.set(card.id, anchors);
		columns.get(depth).append(tile);
	}
	for (const depth of [...columns.keys()].sort((a, b) => a - b)) container.append(columns.get(depth));
	requestAnimationFrame(wires);
}

function wires() {
	const canvas = byId("wires");
	const board = byId("board");
	const bounds = board.getBoundingClientRect();
	const scale = window.devicePixelRatio || 1;
	canvas.width = Math.ceil(board.clientWidth * scale);
	canvas.height = Math.ceil(board.clientHeight * scale);
	canvas.style.transform = `translate(${board.scrollLeft}px, ${board.scrollTop}px)`;
	canvas.style.width = `${canvas.width / scale}px`;
	canvas.style.height = `${canvas.height / scale}px`;
	const context = canvas.getContext("2d");
	if (!context) return;
	context.scale(scale, scale);
	context.lineWidth = 1.6;
	context.strokeStyle = "#66c6ad";
	for (const card of flow.nodes) {
		for (const [name, binding] of Object.entries(card.inputs || {})) {
			const from = cards.get(binding?.node)?.output.get(binding.output);
			const to = cards.get(card.id)?.input.get(name);
			if (!from || !to) continue;
			const start = from.getBoundingClientRect();
			const end = to.getBoundingClientRect();
			const x1 = start.right - bounds.left + 5;
			const y1 = (start.top + start.bottom) / 2 - bounds.top;
			const x2 = end.left - bounds.left - 4;
			const y2 = (end.top + end.bottom) / 2 - bounds.top;
			const distance = Math.max(20, Math.abs(x2 - x1) * .38);
			context.beginPath();
			context.moveTo(x1, y1);
			context.bezierCurveTo(x1 + distance, y1, x2 - distance, y2, x2, y2);
			context.stroke();
		}
	}
}

function labeled(container, title, control) {
	const label = element("label", title);
	control.setAttribute("aria-label", title);
	label.append(control);
	container.append(label);
	return control;
}

function picker(parent, title, values, value, choose) {
	const select = element("select");
	for (const [key, name] of values) {
		const option = element("option", name);
		option.value = key;
		select.append(option);
	}
	select.value = value;
	select.addEventListener("change", () => choose(select.value));
	return labeled(parent, title, select);
}

function field(parent, title, key, type, value, change) {
	const isText = type === "text" || type === "xml";
	const multiline = type === "json" || type === "bits" || type.endsWith("[]");
	const input = element(multiline ? "textarea" : "input");
	input.value = drafts.get(key) ?? (value === undefined ? "" :
		isText || type === "octets" ? value : pretty(value));
	if (drafts.has(key)) input.setAttribute("aria-invalid", "true");
	input.addEventListener("input", () => {
		edit();
		try {
			const text = input.value;
			const val = !text && !isText ? undefined :
				isText || type === "octets" ? text : parse(text);
			change(val);
			drafts.delete(key);
			input.removeAttribute("aria-invalid");
		} catch {
			drafts.set(key, input.value);
			input.setAttribute("aria-invalid", "true");
		}
	});
	return labeled(parent, title, input);
}

function setEntry(target, key, value) {
	if (value === undefined) delete target[key];
	else target[key] = value;
}

function addSetting(form, card, setting) {
	const key = setting.name;
	const value = card.settings[key];
	if (key === "type") {
		const types = [...new Set([...settingTypes, ...settingTypes.map(type => type + "[]"), value])].filter(Boolean);
		picker(form, key, [["", "Choose a type"], ...types.map(type => [type, type])], value || "",
			next => { setEntry(card.settings, key, next || undefined); edit(); render(); });
		return;
	}
	if (key === "protocol" || key === "profile") {
		const choices = key === "protocol" ? ["xml-only", "protobuf-only", "negotiated"] : ["C", "D"];
		picker(form, key, [["", "Choose"], ...choices.map(type => [type, type])], value || "",
			next => { setEntry(card.settings, key, next || undefined); edit(); });
		return;
	}
	field(form, key, card.id + ".settings." + key, setting.type, value,
		next => setEntry(card.settings, key, next));
}

function defaultLiteral(type) {
	if (type.endsWith("[]")) return [];
	if (type === "i64" || type === "u64" || type === "f64") return 0;
	if (type === "bool") return false;
	if (type === "bits") return {hex: "", count: 0};
	if (type === "json") return null;
	return "";
}

function bindRow(container, card, port) {
	const row = element("div", undefined, "input-row");
	const type = concrete(port.type, card);
	const binding = card.inputs[port.name];
	row.append(element("h4", `${port.name} · ${type}${port.optional ? " · optional" : ""}`));
	const candidates = new Map(port.family ? [] : [["", ["Unbound", undefined]]]);
	if (type === "any" || type === "?" || settingTypes.includes(type.replace(/(\[\])+$/, "")))
		candidates.set("literal", ["Typed literal", {type: type === "any" || type === "?" ? "text" : type}]);
	for (const source of flow.nodes) {
		const def = cardDefinition(source);
		if (source === card || (cardDefinition(card)?.startup && !def?.startup)) continue;
		if (port.type === "layout" && !def?.startup) continue;
		for (const output of def?.outputs || []) {
			const actual = concrete(output.type, source);
			if (type !== "any" && type !== actual) continue;
			const value = {node: source.id, output: output.name};
			const name = cardReference(source.id, customName(source));
			candidates.set(JSON.stringify(value), [`${name} → ${output.name} (${actual})`, value]);
		}
	}
	const choice = binding?.node ? JSON.stringify({node: binding.node, output: binding.output}) :
		Object.hasOwn(binding || {}, "value") ? "literal" : "";
	if (choice && !candidates.has(choice))
		candidates.set(choice, ["Incompatible binding", binding]);
	picker(row, `${port.name} binding`, [...candidates].map(([key, [label]]) => [key, label]),
		choice, next => {
			const value = candidates.get(next)[1];
			if (next === "literal") setEntry(card.inputs, port.name, {type: value.type, value: defaultLiteral(value.type)});
			else setEntry(card.inputs, port.name, value);
			drafts.delete(card.id + ".inputs." + port.name);
			edit();
			render();
		});
	if (choice === "literal" && typeof binding?.type === "string") {
		if (type === "any") {
			const types = [...new Set([...settingTypes, ...settingTypes.map(type => type + "[]"), binding.type])];
			picker(row, `${port.name} literal type`, types.map(type => [type, type]), binding.type,
				next => {
					binding.type = next; binding.value = defaultLiteral(next);
					drafts.delete(card.id + ".inputs." + port.name);
					edit(); render();
				});
		}
		field(row, `${port.name} literal`, card.id + ".inputs." + port.name,
			binding.type, binding.value, next => setEntry(binding, "value", next));
	}
	if (port.family) row.append(button("Remove input", () => {
		const current = ports(card).filter(item => item.family === port.family);
		const remaining = current.filter(item => item.name !== port.name).map(item => card.inputs[item.name]);
		for (const item of current) {
			delete card.inputs[item.name];
			drafts.delete(card.id + ".inputs." + item.name);
		}
		remaining.forEach((value, index) => { card.inputs[`${port.family}.${index}`] = value; });
		edit(); render();
	}, `Remove ${port.name}`));
	container.append(row);
}

function layoutFields(parent, card, values, prefix) {
	const add = element("div", undefined, "layout-tools");
	add.append(button("Add field", () => {
		values.push({key: "", number_of_bits: 8}); edit(); render();
	}), button("Add group", () => {
		values.push([{key: "", number_of_bits: 8}]); edit(); render();
	}));
	parent.append(add);
	values.forEach((value, index) => {
		const row = element("div", undefined, "element");
		const head = element("div", undefined, "element-head");
		const id = `${prefix}.${index}`;
		const clearDrafts = () => {
			for (const draft of drafts.keys())
				if (draft.startsWith(prefix + ".")) drafts.delete(draft);
		};
		const wrap = next => { clearDrafts(); values[index] = next; edit(); render(); };
		const move = offset => {
			const other = index + offset;
			clearDrafts();
			[values[index], values[other]] = [values[other], values[index]];
			edit(); render();
		};
		head.append(element("span", `Element ${index + 1}`));
		if (index) head.append(button("↑", () => move(-1), "Move element up"));
		if (index < values.length - 1) head.append(button("↓", () => move(1), "Move element down"));
		head.append(button("Remove", () => { clearDrafts(); values.splice(index, 1); edit(); render(); }, "Remove element"));
		row.append(head);
		const options = element("div", undefined, "layout-tools");
		options.append(button("Wrap optional", () => wrap({optional: value})),
			button("Wrap fixed repeat", () => wrap({repeat: {count: 1, body: value}})),
			button("Wrap counted repeat", () => wrap({repeat: {count_from: "", maximum: 1, body: value}})));
		row.append(options);
		layoutElement(row, card, value, id, wrap);
		parent.append(row);
	});
}

function layoutElement(parent, card, value, path, replace) {
	const body = element("div", undefined, "element-body");
	parent.append(body);
	if (Array.isArray(value)) {
		body.append(element("h4", "Group"));
		layoutFields(body, card, value, path + ".group");
		return;
	}
	if (!value || typeof value !== "object") {
		field(body, "Element JSON", path, "json", value, replace);
		return;
	}
	if (Object.hasOwn(value, "optional")) {
		body.append(element("h4", "Optional"),
			button("Unwrap optional", () => replace(value.optional)));
		layoutElement(body, card, value.optional, path + ".optional",
			next => { value.optional = next; edit(); render(); });
		return;
	}
	if (value.repeat && typeof value.repeat === "object") {
		const repeat = value.repeat;
		body.append(element("h4", "Repeat"), button("Unwrap repeat", () => replace(repeat.body)));
		const fixed = Object.hasOwn(repeat, "count");
		for (const key of fixed ? ["count"] : ["count_from", "maximum", "minimum", "bias"]) {
			field(body, key, path + ".repeat." + key,
				key === "count_from" ? "text" : key === "bias" ? "i64" : "u64",
				repeat[key], next => setEntry(repeat, key, next));
		}
		layoutElement(body, card, repeat.body, path + ".repeat.body",
			next => { repeat.body = next; edit(); render(); });
		return;
	}
	if (Object.hasOwn(value, "recurrence")) {
		field(body, "Element JSON", path, "json", value, replace);
		return;
	}
	const types = ["unsigned", "bool", "twos_complement", "ones_complement", "sign_magnitude",
		"enum", "bits", "octets", "text", "literal"];
	field(body, "Field key", path + ".key", "text", value.key, next => { value.key = next; });
	picker(body, "Wire type", types.map(type => [type, type]), value.type || "unsigned",
		next => { value.type = next; if (next === "bool") value.number_of_bits = 1; edit(); render(); });
	field(body, "Width in bits", path + ".number_of_bits", "u64", value.number_of_bits,
		next => setEntry(value, "number_of_bits", next));
	if (value.type === "text" || value.type === "literal")
		picker(body, "Text encoding", ["default", "ascii_7", "ascii_8", "latin_1", "utf_8"].map(type => [type, type]),
			value.text_encoding || "default", next => { value.text_encoding = next; edit(); });
	if (["text", "bits", "octets"].includes(value.type))
		field(body, "Length field key", path + ".length_from", "text", value.length_from,
			next => setEntry(value, "length_from", next || undefined));
}

function inspector() {
	const panel = byId("inspector");
	const card = cardById(selected);
	panel.replaceChildren();
	if (!card) {
		panel.append(element("h2", "Card configuration"), element("p", "Select a card to edit its settings and connections."));
		return;
	}
	const heading = element("div", undefined, "config-heading");
	const def = cardDefinition(card);
	const actionName = def?.label || card.action;
	heading.append(element("h2", actionName), button("Delete card", () => {
		flow.nodes = flow.nodes.filter(node => node !== card);
		for (const other of flow.nodes) {
			for (const [name, binding] of Object.entries(other.inputs || {}))
				if (binding?.node === card.id) delete other.inputs[name];
		}
		for (const key of drafts.keys()) if (key.startsWith(card.id + ".")) drafts.delete(key);
		selected = undefined; edit(); render();
	}));
	panel.append(heading, element("small", card.id));
	const name = field(panel, "Card name", card.id + ".label", "text", customName(card), text => {
		const label = text.trim() || undefined;
		if (label === card.label) return;
		setEntry(card, "label", label);
		board();
	});
	name.placeholder = actionName;
	if (!def) return;
	card.settings ||= {};
	card.inputs ||= {};
	if (def.settings.length) {
		panel.append(element("h3", "Settings"));
		const settings = element("form");
		settings.addEventListener("submit", event => event.preventDefault());
		for (const setting of def.settings)
			if (!(card.action === "vmf.layout" && setting.name === "elements")) addSetting(settings, card, setting);
		panel.append(settings);
	}
	if (card.action === "vmf.layout") {
		panel.append(element("h3", "Wire order"));
		if (!Array.isArray(card.settings.elements)) {
			field(panel, "Elements JSON", card.id + ".elements", "json", card.settings.elements,
				next => { card.settings.elements = next; });
			panel.append(button("Refresh layout", render));
		} else layoutFields(panel, card, card.settings.elements, card.id + ".elements");
	}
	if (def.inputs.length) {
		panel.append(element("h3", "Inputs"));
		const form = element("form");
		form.addEventListener("submit", event => event.preventDefault());
		for (const port of ports(card)) bindRow(form, card, port);
		for (const port of def.inputs.filter(port => port.indexed)) {
			const type = concrete(port.type, card);
			const addInput = button("Add input", () => {
				let index = 0;
				while (Object.hasOwn(card.inputs, `${port.name}.${index}`)) ++index;
				card.inputs[`${port.name}.${index}`] = {type: type === "any" ? "text" : type,
					value: defaultLiteral(type)};
				edit(); render();
			}, `Add ${port.name} input`);
			addInput.disabled = type.startsWith("?");
			form.append(addInput);
		}
		panel.append(form);
	}
}

function render() {
	board();
	inspector();
}

async function refreshRun() {
	const run = await api("status");
	const signature = JSON.stringify(run);
	if (signature === lastStatus) return;
	lastStatus = signature;
	const state = byId("state");
	state.dataset.running = run.running;
	state.textContent = run.running ? "Running" : "Stopped";
	byId("start").disabled = run.running;
	byId("stop").disabled = !run.running;
	byId("run-diagnostic").textContent = run.diagnostic || "";
	const rows = byId("outcomes");
	rows.replaceChildren();
	for (const outcome of [...run.outcomes].reverse()) {
		const row = element("tr");
		const outcomeCell = element("td", outcome.status);
		outcomeCell.dataset.status = outcome.status;
		const card = cardReference(outcome.node, outcome.label);
		row.append(element("td", outcome.event), element("td", card),
			outcomeCell, element("td", outcome.diagnostic));
		rows.append(row);
	}
}

function openFlow(value) {
	if (value?.format !== "stream-pipeline/1" || !Array.isArray(value.nodes) ||
		value.nodes.length > 256 || value.nodes.some(card =>
			typeof card?.id !== "string" || typeof card?.action !== "string" ||
			["settings", "inputs"].some(key => card[key] !== undefined &&
				(!card[key] || typeof card[key] !== "object" || Array.isArray(card[key])))))
		throw Error("Expected a stream-pipeline/1 flow");
	flow = value;
	drafts.clear();
	selected = flow.nodes[0]?.id;
	render();
}

function flowText() {
	if (drafts.size) throw Error("Complete the highlighted JSON values first");
	return pretty(flow) + "\n";
}

async function init() {
	flow = empty();
	for (const action of await api("catalog")) actions.set(action.name, action);
	refreshPalette();
	try { openFlow(await api("flow")); notice("Ready"); }
	catch (error) { render(); notice(error.message, true); }
	byId("filter").addEventListener("input", refreshPalette);
	byId("import").addEventListener("click", () => byId("file").click());
	byId("file").addEventListener("change", async event => {
		try {
			if (!event.target.files.length) return;
			openFlow(parse(await event.target.files[0].text()));
			edit();
			notice("Imported flow · unsaved changes");
		} catch (error) {
			notice(error.message, true);
		} finally {
			event.target.value = "";
		}
	});
	runClick("export", async () => {
		const link = element("a");
		const url = URL.createObjectURL(new Blob([flowText()], {type: "application/json"}));
		link.href = url;
		link.download = "flow.json";
		link.click();
		setTimeout(() => URL.revokeObjectURL(url), 1000);
	});
	runClick("validate", async () => notice((await api("validate", "POST", flowText())).message));
	runClick("save", async () => {
		const snapshot = flowText();
		const result = await api("flow", "POST", snapshot);
		dirty = drafts.size > 0 || snapshot !== pretty(flow) + "\n";
		notice(dirty ? "Saved snapshot · unsaved changes" : result.message);
	});
	runClick("start", async () => {
		const result = await api("start", "POST");
		notice(dirty ? "Started saved flow · edits are unsaved" : result.message);
		await refreshRun();
	});
	runClick("stop", async () => {
		notice((await api("stop", "POST")).message);
		await refreshRun();
	});
	new ResizeObserver(() => requestAnimationFrame(wires)).observe(byId("board"));
	byId("board").addEventListener("scroll", () => requestAnimationFrame(wires));
	await refreshRun();
	setInterval(() => refreshRun().catch(() => {}), 600);
}

init().catch(error => notice(error.message, true));
