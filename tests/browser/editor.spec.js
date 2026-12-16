const {test, expect} = require("@playwright/test");
const {once} = require("node:events");
const {spawn, execFile} = require("node:child_process");
const {promisify} = require("node:util");
const dgram = require("node:dgram");
const net = require("node:net");
const fs = require("node:fs/promises");
const os = require("node:os");
const path = require("node:path");

const runner = process.env.STREAM_PIPELINE;
const run = promisify(execFile);
const host = "127.0.0.1";
const root = path.resolve(__dirname, "../..");
const ref = (node, output) => ({node, output});

function moduleOptions(...modules) {
	const directory = path.dirname(path.resolve(runner));
	return modules.flatMap(module => ["--module", path.join(directory, `stream_${module}.so`)]);
}

function delay(ms) {
	return new Promise(resolve => setTimeout(resolve, ms));
}

async function udp() {
	const socket = dgram.createSocket("udp4");
	socket.bind(0, host);
	await once(socket, "listening");
	return socket;
}

async function freeUdp() {
	const socket = await udp();
	const port = socket.address().port;
	await new Promise(resolve => socket.close(resolve));
	return port;
}

async function freeHttp() {
	const listener = net.createServer();
	listener.listen(0, host);
	await once(listener, "listening");
	const port = listener.address().port;
	await new Promise(resolve => listener.close(resolve));
	return port;
}

function packet(socket) {
	return new Promise((resolve, reject) => {
		const timer = setTimeout(() => {
			socket.off("message", receive);
			reject(new Error("UDP output timed out"));
		}, 7000);
		function receive(message) { clearTimeout(timer); resolve(message); }
		socket.once("message", receive);
	});
}

async function send(socket, xml, port) {
	await new Promise((resolve, reject) =>
		socket.send(xml, port, host, error => error ? reject(error) : resolve()));
}

async function waitHttp(url, service) {
	for (let i = 0; i < 100 && service.exitCode === null; ++i) {
		try { if ((await fetch(url + "/api/catalog")).ok) return; }
		catch { /* The listener is still starting. */ }
		await delay(35);
	}
	throw Error("Editor did not open its loopback listener");
}

async function stop(child) {
	if (child.exitCode !== null || child.signalCode !== null) return;
	const done = once(child, "exit");
	child.kill();
	const timer = setTimeout(() => child.kill("SIGKILL"), 2000);
	try { await done; } finally { clearTimeout(timer); }
}

async function waitUdp(port) {
	for (let i = 0; i < 100; ++i) {
		const probe = dgram.createSocket("udp4");
		try {
			await new Promise((resolve, reject) => {
				probe.once("error", reject);
				probe.bind(port, host, resolve);
			});
		} catch (error) {
			probe.close();
			if (error.code === "EADDRINUSE") return;
			throw error;
		}
		await new Promise(resolve => probe.close(resolve));
		await delay(20);
	}
	throw Error("Headless runner did not bind UDP");
}

async function decode(dir, layout, revision, bytes) {
	const input = path.join(dir, revision + ".vmf");
	const output = path.join(dir, revision + ".json");
	const flowPath = path.join(dir, "decode-" + revision + ".json");
	await fs.writeFile(input, bytes);
	await fs.writeFile(flowPath, JSON.stringify({format: "stream-pipeline/1", nodes: [
		layout,
		{id: "file", action: "file.read", settings: {path: input, max_bytes: bytes.length}},
		{id: "decode", action: "vmf.decode", settings: {profile: revision, max_json_bytes: 4096, max_working_bytes: 2097152},
			inputs: {data: ref("file", "data"), layout: ref(layout.id, "layout")}},
		{id: "json", action: "json.serialize", inputs: {value: ref("decode", "value")}},
		{id: "bytes", action: "core.cast", settings: {type: "octets"},
			inputs: {value: ref("json", "text")}},
		{id: "result", action: "file.write", settings: {path: output},
			inputs: {data: ref("bytes", "value")}},
	]}));
	await run(runner, [...moduleOptions("vmf"), "run", flowPath], {timeout: 7000});
	return JSON.parse(await fs.readFile(output, "utf8"));
}

test("author a CoT flow and decode both outputs after headless reload", async ({page}) => {
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-editor-"));
	const target = path.join(dir, "saved.json");
	const legacyField = {id: "legacy-field", action: "vmf.field", settings: {key: "legacy", type: "text"}};
	await fs.writeFile(target, JSON.stringify({format: "stream-pipeline/1", nodes: [legacyField]}));
	const httpPort = await freeHttp();
	const service = spawn(runner, [...moduleOptions("xml", "tak", "vmf"), "serve", target, "--port", String(httpPort)],
		{stdio: ["ignore", "ignore", "inherit"]});
	const sinkC = await udp();
	const sinkD = await udp();
	const sender = await udp();
	let headless;
	const browserErrors = [];
	page.on("pageerror", error => browserErrors.push(error.message));
	try {
		const url = `http://${host}:${httpPort}`;
		await waitHttp(url, service);
		await page.goto(url);
		const palette = page.getByRole("complementary", {name: "Action palette"});
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const add = async label => {
			await palette.getByRole("button", {name: label, exact: true}).click();
			return config.locator(".config-heading + small").textContent();
		};
		const setting = (name, value) => config.getByLabel(name, {exact: true}).fill(String(value));
		const choose = (name, value) => config.getByLabel(name, {exact: true}).selectOption(value);
		const connect = (port, from, output) => choose(port + " binding", JSON.stringify(ref(from, output)));
		const cardTile = id => page.getByRole("button", {name: "Configure " + id, exact: true});
		const notice = page.getByRole("status");
		const sourcePort = await freeUdp();

		const vmfFields = page.locator("#palette > section").filter({
			has: page.getByRole("heading", {name: "VMF Fields", exact: true}),
		});
		await expect(vmfFields.getByRole("button")).toHaveCount(6);
		for (const label of ["Boolean Field", "Unsigned Integer Field", "Signed Integer Field",
			"Text Field", "Bit Field", "Octet Field"])
			await expect(vmfFields.getByRole("button", {name: label, exact: true})).toBeVisible();
		await expect(palette.getByRole("button", {name: "VMF Field", exact: true})).toHaveCount(0);
		await expect(palette.getByRole("button", {name: "VMF JSON Report", exact: true})).toBeVisible();
		const search = palette.getByRole("searchbox");
		await search.fill("VMF Field");
		await expect(vmfFields.getByRole("button")).toHaveCount(6);
		await search.clear();
		await expect(config.getByLabel("type", {exact: true})).toHaveValue("text");

		const source = await add("Receive UDP");
		await page.getByRole("button", {name: "Validate", exact: true}).click();
		await expect(notice).toContainText("missing setting");
		await setting("address", host);
		const portInput = config.getByRole("spinbutton", {name: "port", exact: true});
		await expect(portInput).toHaveAttribute("min", "0");
		await expect(portInput).toHaveAttribute("step", "1");
		await setting("port", sourcePort);
		const cot = await add("Normalize TAK datagram");
		await connect("data", source, "data");
		const valid = await add("Validate CoT");
		await connect("xml", cot, "xml");

		const layout = await add("VMF Layout");
		await setting("message_number", "K01.1");
		await config.getByRole("button", {name: "Add field", exact: true}).click();
		const first = config.locator(".element").first();
		await first.getByLabel("Field key").fill("code");
		await first.getByRole("spinbutton", {name: "Width in bits"}).fill("6");
		await config.getByRole("button", {name: "Add field", exact: true}).click();
		const second = config.locator(".element").nth(1);
		await second.getByLabel("Field key").fill("note");
		await second.getByLabel("Wire type").selectOption("text");
		await second.getByLabel("Text encoding").selectOption("ascii_8");
		await second.getByLabel("Wire type").selectOption("literal");
		await expect(second.getByLabel("Text encoding").locator("option"))
			.toHaveText(["default", "ascii_7"]);
		await second.getByLabel("Wire type").selectOption("text");
		await expect(second.getByLabel("Text encoding")).toHaveValue("default");
		await second.getByLabel("Text encoding").selectOption("ascii_8");
		await expect(second.locator("datalist option")).toHaveAttribute("value", "code");
		await second.getByLabel("Width in bits").fill("24");
		await second.getByRole("button", {name: "Wrap optional", exact: true}).click();
		await expect(second.getByRole("heading", {name: "Optional"})).toBeVisible();
		await config.getByRole("button", {name: "Add field", exact: true}).click();
		const third = config.locator(".element").nth(2);
		await third.getByLabel("Field key").fill("flag");
		await third.getByLabel("Wire type").selectOption("bits");
		await third.getByLabel("Width in bits").fill("5");
		await third.getByRole("button", {name: "Wrap indicator recurrence", exact: true}).click();
		await third.getByLabel("Repeat key", {exact: true}).fill("flags");
		await third.getByRole("spinbutton", {name: "maximum", exact: true}).fill("2");

		const numberPath = await add("Select XPath");
		await setting("expression", "/event/detail/sample/@code");
		await connect("xml", valid, "xml");
		const resolved = await add("Optional Default");
		await connect("value", numberPath, "text");
		await choose("fallback binding", "literal");
		await config.getByLabel("fallback literal", {exact: true}).fill("0");
		const cast = await add("Checked cast");
		await choose("type", "u64");
		await connect("value", resolved, "value");
		await expect(cardTile(numberPath)).toContainText("Select XPath");
		await cardTile(numberPath).click();
		const name = config.getByLabel("Card name", {exact: true});
		await name.fill("Extract code");
		await name.press("Tab");
		await expect(cardTile(numberPath)).toContainText("Extract code");
		await cardTile(resolved).click();
		const binding = config.getByLabel("value binding", {exact: true});
		await expect(binding).toHaveValue(JSON.stringify(ref(numberPath, "text")));
		await expect(binding.locator("option:checked")).toContainText("Extract code");
		const field = await add("Unsigned Integer Field");
		await expect(config.locator("datalist option")).toHaveAttribute("value", "code");
		await setting("key", "code");
		await expect(config.getByLabel("type", {exact: true})).toHaveCount(0);
		await expect(config.getByLabel("value binding", {exact: true}).locator("option"))
			.toHaveText(["Unbound", "Typed literal", `${cast} → value (u64)`]);
		await connect("value", cast, "value");
		await connect("layout", layout, "layout");
		const optionalPath = await add("Select XPath");
		await setting("expression", "/event/detail/sample/@note");
		await connect("xml", valid, "xml");
		const note = await add("Optional Default");
		await connect("value", optionalPath, "text");
		await choose("fallback binding", "literal");
		await setting("fallback literal", "N/A");
		const optional = await add("Text Field");
		await setting("key", "note");
		await connect("value", note, "value");
		const flags = [];
		for (const [index, hex] of ["0a", "1f"].entries()) {
			flags.push(await add("Bit Field"));
			await setting("key", "flag");
			const append = config.getByRole("button", {name: "Add occurrence item", exact: true});
			await append.click();
			await config.getByRole("spinbutton", {name: "occurrence item 1", exact: true}).fill(String(index));
			await expect(config.getByRole("spinbutton", {name: "occurrence item 1", exact: true}))
				.toHaveAttribute("aria-description", "flags");
			if (index === 1) {
				await append.click();
				await config.getByRole("button", {name: "Remove occurrence item 2", exact: true}).click();
				await expect(config.getByRole("spinbutton", {name: "occurrence item 2", exact: true})).toHaveCount(0);
			}
			await choose("value binding", "literal");
			await setting("value literal", JSON.stringify({hex, count: 5}));
		}
		const join = await add("Build array");
		await config.getByLabel("type expression", {exact: true}).fill("optional<field>");
		await config.getByRole("button", {name: "Apply type expression"}).click();
		await config.getByRole("button", {name: "Add item input"}).click();
		await connect("item.0", field, "field");
		await config.getByRole("button", {name: "Add item input"}).click();
		await connect("item.1", optional, "field");
		for (const [index, id] of flags.entries()) {
			await config.getByRole("button", {name: "Add item input"}).click();
			await connect("item." + (index + 2), id, "field");
		}
		const count = await add("VMF Recurrence Count");
		await expect(config.locator("datalist option")).toHaveAttribute("value", "flags");
		await setting("key", "flags");
		await choose("value binding", "literal");
		await setting("value literal", 2);
		const controls = await add("Build array");
		await config.getByLabel("type expression", {exact: true}).fill("optional<vmf.control>");
		await config.getByRole("button", {name: "Apply type expression"}).click();
		await config.getByRole("button", {name: "Add item input"}).click();
		await connect("item.0", count, "control");
		const payload = await add("Assemble VMF payload");
		await setting("max_working_bytes", 65536);
		await connect("layout", layout, "layout");
		await connect("fields", join, "array");
		await connect("controls", controls, "array");
		const header = await add("VMF Header");
		await choose("precedence", "priority");
		const c = await add("Encode VMF C");
		const limits = {max_encoded_bytes: 1024, max_working_bytes: 2097152};
		for (const [key, value] of Object.entries(limits)) await setting(key, value);
		await expect(config.getByLabel("max_json_bytes", {exact: true})).toHaveCount(0);
		await expect(config.getByLabel("unused_fields", {exact: true})).toHaveCount(0);
		await expect(cardTile(c).locator(".port.output")).toHaveText(["data · octets ∘"]);
		await connect("layout", layout, "layout");
		await connect("payload", payload, "payload");
		await connect("header", header, "header");
		const d = await add("Encode VMF D");
		for (const [key, value] of Object.entries(limits)) await setting(key, value);
		await expect(cardTile(d).locator(".port.output")).toHaveText(["data · octets ∘"]);
		await connect("layout", layout, "layout");
		await connect("payload", payload, "payload");
		await connect("header", header, "header");
		for (const [encoding, socket] of [[c, sinkC], [d, sinkD]]) {
			await add("Send UDP");
			await setting("address", host);
			await setting("port", socket.address().port);
			await connect("data", encoding, "data");
		}
		const unsigned = await add("Constant");
		await choose("type", "u64");
		await choose("value binding", "literal");
		const literal = config.getByRole("spinbutton", {name: "value literal", exact: true});
		for (const invalid of ["1.5", "18446744073709551616"]) {
			await literal.fill(invalid);
			await expect(literal).toHaveAttribute("aria-invalid", "true");
		}
		await literal.fill("18446744073709551615");
		await literal.press("ArrowDown");
		await expect(literal).toHaveValue("18446744073709551614");
		await literal.press("ArrowUp");
		await expect(literal).toHaveValue("18446744073709551615");
		const signed = await add("Constant");
		await choose("type", "i64");
		await choose("value binding", "literal");
		await expect(literal).toHaveAttribute("step", "1");
		await literal.fill("-9223372036854775808");
		await add("Constant");
		await choose("type", "f64");
		await choose("value binding", "literal");
		await expect(literal).toHaveAttribute("step", "any");
		await literal.fill("9007199254740993");
		await page.getByRole("button", {name: "Validate", exact: true}).click();
		await expect(notice).toContainText(/invalid typed literal|Complete the highlighted/);
		await literal.fill("-0.125");
		await page.getByRole("button", {name: "Validate", exact: true}).click();
		await expect(notice).toHaveText("Valid flow");
		const memory = page.locator("#memory-estimate");
		await expect(memory).toContainText(/Pipeline memory pool: [\d,]+ bytes/);
		await expect(memory).toContainText("excludes SDK heap");
		await literal.fill("-0.25");
		await expect(memory).toBeHidden();
		await literal.fill("-0.125");
		await page.getByRole("button", {name: "Save flow", exact: true}).click();
		await expect(notice).toHaveText("Flow saved");
		await expect(memory).toBeVisible();

		const savedText = await fs.readFile(target, "utf8");
		expect(savedText).toContain("18446744073709551615");
		expect(savedText).toContain("-9223372036854775808");
		expect(savedText).toContain("-0.125");
		const saved = JSON.parse(savedText);
		expect(saved.format).toBe("stream-pipeline/1");
		expect(saved.nodes.find(card => card.id === legacyField.id)).toEqual({...legacyField, inputs: {}});
		expect(saved.nodes.find(card => card.id === field)).toMatchObject({
			action: "vmf.field.u64", settings: {key: "code"},
		});
		expect(saved.nodes.find(card => card.id === header).settings.precedence).toBe("priority");
		expect(saved.nodes.find(card => card.id === layout).settings.elements[2]).toEqual({
			key: "flags", recurrence: {maximum: 2, body: {key: "flag", type: "bits", number_of_bits: 5}},
		});
		expect(saved.nodes.find(card => card.id === numberPath)).toMatchObject({
			action: "xml.xpath", label: "Extract code", inputs: {xml: ref(valid, "xml")},
		});
		expect(saved.nodes.find(card => card.id === resolved).inputs.value).toEqual(ref(numberPath, "text"));
		const download = page.waitForEvent("download");
		await page.getByRole("button", {name: "Export JSON", exact: true}).click();
		const exported = path.join(dir, "exported.json");
		await (await download).saveAs(exported);
		expect(await fs.readFile(exported, "utf8")).toEqual(savedText);
		await page.reload();
		await expect(page.getByRole("button", {name: "Configure " + payload, exact: true})).toBeVisible();
		await expect(cardTile(numberPath)).toContainText("Extract code");
		for (const [id, value] of [[unsigned, "18446744073709551615"], [signed, "-9223372036854775808"]]) {
			await cardTile(id).press("Enter");
			await expect(literal).toHaveValue(value);
		}
		await page.locator("#file").setInputFiles(exported);
		await expect(notice).toContainText("Imported flow");
		await expect(cardTile(numberPath)).toContainText("Extract code");

		await page.getByRole("button", {name: "Configure " + numberPath, exact: true}).click();
		await name.fill("");
		await expect(cardTile(numberPath)).toContainText("Select XPath");
		await name.fill("Unsaved name");
		await setting("expression", "/event/@does_not_exist");
		const log = page.getByRole("region", {name: "Event log"});
		await log.getByRole("button", {name: "Hide event log"}).click();
		await expect(log.getByRole("table")).toBeHidden();
		await page.getByRole("button", {name: "Start saved flow", exact: true}).click();
		await expect(page.locator("#state")).toHaveText("Running");
		const xml = await fs.readFile(path.join(root, "examples/synthetic.xml"));
		const guiDatagrams = Promise.all([packet(sinkC), packet(sinkD)]);
		await send(sender, xml, sourcePort);
		const gui = await guiDatagrams;
		await log.getByRole("button", {name: "Show event log"}).click();
		await expect(log.getByRole("columnheader", {name: "Event"})).toBeVisible();
		await expect(page.locator("#outcomes").getByText("ok", {exact: true}).first()).toBeVisible();
		const savedOutcome = page.getByRole("cell", {name: `Extract code (${numberPath})`, exact: true});
		await expect(savedOutcome).toBeVisible();
		await page.getByRole("button", {name: "Stop flow", exact: true}).click();
		await expect(page.locator("#state")).toHaveText("Stopped");

		headless = spawn(runner, [...moduleOptions("xml", "tak", "vmf"), "run", target, "--events", "1"],
			{stdio: "ignore"});
		const exited = once(headless, "exit");
		await waitUdp(sourcePort);
		const datagrams = Promise.all([packet(sinkC), packet(sinkD)]);
		await send(sender, xml, sourcePort);
		const packets = await datagrams;
		expect(await exited).toEqual([0, null]);
		expect(packets).toEqual(gui);
		const authoredLayout = saved.nodes.find(card => card.id === layout);
		for (const [index, revision] of ["C", "D"].entries()) {
			const result = await decode(dir, authoredLayout, revision, packets[index]);
			expect(result.identity).toEqual({area: 1, number: 1, umf: 2, version: index ? 7 : 8});
			expect(result.fields).toEqual([
				{key: "code", occurrence: [], type: "u64", value: 17},
				{key: "note", occurrence: [], type: "text", value: "N/A"},
				{key: "flag", occurrence: [0], type: "bits", value: {hex: "0a", count: 5}},
				{key: "flag", occurrence: [1], type: "bits", value: {hex: "1f", count: 5}},
			]);
		}
		expect(browserErrors).toEqual([]);
	} finally {
		if (headless) await stop(headless);
		await stop(service);
		sender.close();
		sinkC.close();
		sinkD.close();
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("save and reload optional and literal boolean toggles", async ({page}) => {
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-bool-"));
	const target = path.join(dir, "saved.json");
	await fs.writeFile(target, JSON.stringify({format: "stream-pipeline/1", nodes: [
		{id: "header", action: "vmf.header"},
		{id: "source", action: "file.read", settings: {path: path.join(root, "examples/synthetic.xml"), max_bytes: 328}},
		{id: "flag", action: "core.constant", settings: {type: "bool"},
			inputs: {value: {type: "bool", value: true}}},
	]}));
	const httpPort = await freeHttp();
	const service = spawn(runner, [...moduleOptions("vmf"), "serve", target, "--port", String(httpPort)],
		{stdio: ["ignore", "ignore", "inherit"]});
	try {
		const url = `http://${host}:${httpPort}`;
		await waitHttp(url, service);
		await page.goto(url);
		const palette = page.getByRole("complementary", {name: "Action palette"});
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const checkbox = name => config.getByRole("checkbox", {name, exact: true});
		const reloadCard = async id => {
			await page.reload();
			await page.getByRole("button", {name: "Configure " + id, exact: true}).click();
		};
		const saveCard = async id => {
			await page.getByRole("button", {name: "Save flow", exact: true}).click();
			await expect(page.getByRole("status")).toHaveText("Flow saved");
			const saved = JSON.parse(await fs.readFile(target, "utf8"));
			return saved.nodes.find(card => card.id === id);
		};

		const machine = checkbox("machine_ack");
		const operator = checkbox("operator_ack");
		const useDefault = config.getByRole("button", {name: "Use default for machine_ack", exact: true});
		await expect(machine).toHaveJSProperty("indeterminate", true);
		await expect(operator).toHaveJSProperty("indeterminate", true);
		await machine.click();
		await operator.click();
		await expect(machine).toBeChecked();
		await expect(machine).toHaveJSProperty("indeterminate", false);
		expect((await saveCard("header")).settings).toMatchObject({machine_ack: true, operator_ack: true});

		await reloadCard("header");
		await expect(machine).toBeChecked();
		await machine.click();
		await expect(machine).not.toBeChecked();
		expect((await saveCard("header")).settings).toMatchObject({machine_ack: false, operator_ack: true});

		await reloadCard("header");
		await expect(machine).not.toBeChecked();
		await expect(machine).toHaveJSProperty("indeterminate", false);
		await useDefault.click();
		await expect(machine).toHaveJSProperty("indeterminate", true);
		expect((await saveCard("header")).settings).toEqual({operator_ack: true});
		await reloadCard("header");
		await expect(machine).toHaveJSProperty("indeterminate", true);
		await expect(operator).toBeChecked();

		await palette.getByRole("button", {name: "Constant", exact: true}).click();
		const constant = await config.locator(".config-heading + small").textContent();
		await config.getByLabel("type", {exact: true}).selectOption("bool");
		const binding = config.getByLabel("value binding", {exact: true});
		await binding.selectOption("literal");
		const literal = checkbox("value literal");
		await expect(literal).not.toBeChecked();
		await expect(literal).toHaveJSProperty("indeterminate", false);
		await expect(config.getByRole("button", {name: /Use default/})).toHaveCount(0);
		await literal.press("Space");
		await expect(literal).toBeChecked();
		expect((await saveCard(constant)).inputs.value).toEqual({type: "bool", value: true});

		await reloadCard(constant);
		await expect(literal).toBeChecked();
		await literal.press("Space");
		await expect(literal).not.toBeChecked();
		expect((await saveCard(constant)).inputs.value).toEqual({type: "bool", value: false});
		const reference = ref("flag", "value");
		await binding.selectOption(JSON.stringify(reference));
		await expect(literal).toHaveCount(0);
		expect((await saveCard(constant)).inputs.value).toEqual(reference);
		await reloadCard(constant);
		await expect(binding).toHaveValue(JSON.stringify(reference));
		await expect(literal).toHaveCount(0);
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("save an IPv4 multicast card with an automatic, IPv4, or named interface", async ({page}) => {
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-multicast-"));
	const target = path.join(dir, "saved.json");
	const httpPort = await freeHttp();
	const service = spawn(runner, ["serve", target, "--port", String(httpPort)],
		{stdio: ["ignore", "ignore", "inherit"]});
	try {
		const url = `http://${host}:${httpPort}`;
		await waitHttp(url, service);
		await page.goto(url);
		await page.getByRole("button", {name: "Receive IPv4 multicast", exact: true}).click();
		const config = page.getByRole("complementary", {name: "Card configuration"});
		await config.getByLabel("group", {exact: true}).fill("239.2.3.1");
		await config.getByLabel("port", {exact: true}).fill("6969");
		const iface = config.getByLabel("interface", {exact: true});
		const save = page.getByRole("button", {name: "Save flow", exact: true});
		const notice = page.getByRole("status");
		await save.click();
		await expect(notice).toHaveText("Flow saved");
		const omitted = JSON.parse(await fs.readFile(target, "utf8"));
		expect(omitted.entry.nodes[0].settings).not.toHaveProperty("interface");

		await iface.fill(host);
		await iface.clear();
		await save.click();
		await expect(notice).toHaveText("Flow saved");
		const saved = JSON.parse(await fs.readFile(target, "utf8"));
		const card = saved.entry.nodes[0];
		expect(card.action).toBe("multicast.receive");
		expect(card.settings).toMatchObject({group: "239.2.3.1", port: 6969});
		expect(card.settings.interface ?? "").toBe("");

		await iface.fill(host);
		await save.click();
		await expect(notice).toHaveText("Flow saved");
		const explicit = JSON.parse(await fs.readFile(target, "utf8"));
		expect(explicit.entry.nodes[0].settings.interface).toBe(host);
		await iface.fill("lo");
		await save.click();
		await expect(notice).toHaveText("Flow saved");
		const named = JSON.parse(await fs.readFile(target, "utf8"));
		expect(named.entry.nodes[0].settings.interface).toBe("lo");
		await iface.fill("eth/0");
		await save.click();
		await expect(notice).toContainText("invalid IPv4 multicast interface");
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("save and reload the UDP multicast output interface", async ({page}) => {
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-multicast-output-"));
	const target = path.join(dir, "saved.json");
	await fs.writeFile(target, JSON.stringify({format: "stream-pipeline/1", nodes: [
		{id: "receive", action: "udp.receive", settings: {address: host, port: 6968}},
		{id: "send", action: "udp.send", settings: {address: "239.2.3.1", port: 6969},
			inputs: {data: ref("receive", "data")}},
	]}));
	const httpPort = await freeHttp();
	const service = spawn(runner, ["serve", target, "--port", String(httpPort)],
		{stdio: ["ignore", "ignore", "inherit"]});
	try {
		const url = `http://${host}:${httpPort}`;
		await waitHttp(url, service);
		await page.goto(url);
		const send = page.getByRole("button", {name: "Configure send", exact: true});
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const iface = config.getByLabel("interface", {exact: true});
		const save = page.getByRole("button", {name: "Save flow", exact: true});
		await send.click();
		await expect(iface).toHaveValue("");
		await iface.fill(host);
		await save.click();
		await expect(page.getByRole("status")).toHaveText("Flow saved");
		const saved = JSON.parse(await fs.readFile(target, "utf8"));
		expect(saved.nodes.find(card => card.id === "send").settings.interface).toBe(host);
		await page.reload();
		await send.click();
		await expect(iface).toHaveValue(host);
		await iface.clear();
		await save.click();
		await expect(page.getByRole("status")).toHaveText("Flow saved");
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("open an empty saved flow as a blank project", async ({page}) => {
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-empty-"));
	const target = path.join(dir, "saved.json");
	await fs.writeFile(target, "");
	const httpPort = await freeHttp();
	const service = spawn(runner, ["serve", target, "--port", String(httpPort)],
		{stdio: ["ignore", "ignore", "inherit"]});
	try {
		const url = `http://${host}:${httpPort}`;
		await waitHttp(url, service);
		const notice = page.getByRole("status");
		const expectBlankFile = async contents => {
			await expect(notice).toHaveText("Ready");
			await expect(page.getByRole("heading", {name: "Entry · main"})).toBeVisible();
			expect(await fs.readFile(target, "utf8")).toBe(contents);
		};
		await page.goto(url);
		await expectBlankFile("");
		const whitespace = " \t\r\n";
		await fs.writeFile(target, whitespace);
		await page.reload();
		await expectBlankFile(whitespace);
		await fs.writeFile(target, "{");
		await page.reload();
		await expect(notice).toHaveAttribute("data-error", "true");
		expect(await fs.readFile(target, "utf8")).toBe("{");
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("stream JSON array items through the saved event queue", async ({page}) => {
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-json-array-"));
	const port = await freeHttp();
	const source = path.join(dir, "array.json");
	const flowFile = path.join(dir, "flow.json");
	await fs.writeFile(source, '[3,null,{"sample":8}]');
	await fs.writeFile(flowFile, JSON.stringify({format: "stream-pipeline/3",
		event_queue_capacity: 2, records: {}, pipelines: {}, entry: {name: "main", nodes: [
			{id: "file", action: "file.read", settings: {path: source, max_bytes: 21}},
			{id: "text", action: "core.cast", settings: {type: "text"}, inputs: {value: ref("file", "data")}},
			{id: "parse", action: "json.parse", inputs: {text: ref("text", "value")}},
		]}}));
	const service = spawn(path.resolve(runner), ["serve", "--port", String(port)],
		{cwd: dir, stdio: "ignore"});
	try {
		const url = `http://${host}:${port}`;
		await waitHttp(url, service);
		await page.goto(url);
		const click = name => page.getByRole("button", {name, exact: true}).click();
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const bind = (node, output) => config.getByLabel("value binding", {exact: true})
			.selectOption(JSON.stringify(ref(node, output)));
		await click("Event queue");
		await expect(config.getByLabel("Event queue capacity")).toHaveValue("2");
		const budget = config.getByLabel("Shared buffer capacity (bytes)", {exact: true});
		await expect(budget).toHaveValue("8388608");
		await budget.fill("0");
		await expect(budget).toHaveAttribute("aria-invalid", "true");
		await budget.fill("16384");
		await click("JSON Array Items");
		await bind("parse", "value");
		await click("Serialize JSON");
		await bind("array-items-1", "value");
		await click("Validate");
		await expect(page.getByRole("status")).toHaveText("Valid flow");
		const memory = page.locator("#memory-estimate");
		await expect(memory).not.toContainText("bytes of shared buffer");
		await click("Configure file");
		await config.getByLabel("max_bytes", {exact: true}).fill("");
		await click("Save flow");
		await expect(page.getByRole("status")).toHaveText("Flow saved");
		await expect(memory).toContainText("including 16,384 bytes of shared buffer");
		const saved = JSON.parse(await fs.readFile(flowFile, "utf8"));
		expect(saved.buffer_pool_bytes).toBe(16384);
		await page.reload();
		await click("Event queue");
		await expect(budget).toHaveValue("16384");
		await click("Start saved flow");
		const rows = page.locator("#outcomes tr").filter({
			has: page.getByRole("cell", {name: "serialize-1 main", exact: true}),
		});
		await expect(rows).toHaveCount(3);
		await expect(rows.locator("td:first-child")).toHaveText(["4", "3", "2"]);
		await expect(rows.locator("[data-status]")).toHaveText(["ok", "ok", "ok"]);
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("author multiline core comments", async ({page}) => {
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-comment-"));
	const file = path.join(dir, "flow.json");
	await fs.writeFile(file, JSON.stringify({format: "stream-pipeline/3",
		records: {}, pipelines: {}, entry: {name: "main", nodes: [
			{id: "source", action: "file.read", settings: {path: file,
				max_bytes: 4096}},
		]}}));
	const port = await freeHttp();
	const service = spawn(runner, ["serve", file, "--port", String(port)],
		{stdio: "ignore"});
	try {
		const url = `http://${host}:${port}`;
		await waitHttp(url, service);
		await page.goto(url);
		const palette = page.getByRole("complementary", {
			name: "Action palette"});
		const config = page.getByRole("complementary", {
			name: "Card configuration"});
		await palette.getByRole("button", {name: "Comment", exact: true}).click();
		const text = config.getByRole("textbox", {name: "text", exact: true});
		expect(await text.evaluate(node => node.tagName)).toBe("TEXTAREA");
		const note = "Explains this part of the mapping.\nNo wire data changes.";
		await text.fill(note);
		await expect(page.getByRole("button", {
			name: "Configure comment-1", exact: true})).toContainText(note);
		await page.getByRole("button", {name: "Save flow", exact: true}).click();
		await expect(page.getByRole("status")).toHaveText("Flow saved");
		const saved = JSON.parse(await fs.readFile(file, "utf8"));
		expect(saved.entry.nodes).toContainEqual({id: "comment-1",
			action: "core.comment", settings: {text: note}, inputs: {}});
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("configure and connect numeric arithmetic cards", async ({page}) => {
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-arithmetic-"));
	const file = path.join(dir, "flow.json");
	await fs.writeFile(file, JSON.stringify({format: "stream-pipeline/3",
		records: {}, pipelines: {}, entry: {name: "main", nodes: [
			{id: "input", action: "file.read", settings: {path: file, max_bytes: 8192}},
		]}}));
	const port = await freeHttp();
	const service = spawn(runner, ["serve", file, "--port", String(port)], {stdio: "ignore"});
	try {
		const url = `http://${host}:${port}`;
		await waitHttp(url, service);
		await page.goto(url);
		const click = name => page.getByRole("button", {name, exact: true}).click();
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const control = name => config.getByLabel(name, {exact: true});
		for (const [label, type] of [["Add", "i64"], ["Subtract", "u64"],
			["Multiply", "f64"], ["Divide", "f64"], ["Equal", "i64"]]) {
			await click(label);
			await expect(control("type")).toHaveValue("i64");
			await expect(control("type").locator("option")).toHaveText(["i64", "u64", "f64"]);
			await expect(control("type expression")).toHaveCount(0);
			await control("type").selectOption(type);
			if (label === "Divide") {
				const inputs = control("left binding");
				await expect(inputs.locator("option").filter({hasText: "subtract-1"})).toHaveCount(0);
				await inputs.selectOption(JSON.stringify(ref("multiply-1", "value")));
			} else {
				await control("left binding").selectOption("literal");
				await control("left literal").fill("3");
			}
			await control("right binding").selectOption("literal");
			await control("right literal").fill("2");
			if (label === "Add") {
				await control("left literal").fill("9007199254740993");
				await control("type").selectOption("f64");
				await expect(control("left binding").locator("option:checked")).toHaveText(
					"Incompatible i64 literal · 9007199254740993");
				await control("type").selectOption("i64");
				await expect(control("left literal")).toHaveValue("9007199254740993");
				await control("type").selectOption("f64");
				await control("left binding").selectOption("literal");
				await control("left literal").fill("3.5");
				await control("right binding").selectOption("literal");
				await control("right literal").fill("2");
			}
		}
		await click("Save flow");
		await expect(page.getByRole("status")).toHaveText("Flow saved");
		await page.reload();
		await click("Configure divide-1");
		await expect(control("type")).toHaveValue("f64");
		await expect(control("left binding")).toHaveValue(JSON.stringify(ref("multiply-1", "value")));
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("wire nested tuple cards and require all members before saving", async ({page}) => {
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-tuples-"));
	const file = path.join(dir, "flow.json");
	await fs.writeFile(file, JSON.stringify({format: "stream-pipeline/3",
		records: {}, pipelines: {}, entry: {name: "main", nodes: [
			{id: "input", action: "file.read", settings: {path: file, max_bytes: 8192}},
			{id: "other", action: "file.read", settings: {path: file, max_bytes: 8192}},
			{id: "child", action: "optional.each", inputs: {value: ref("input", "data")}},
			{id: "batch", action: "vmf.fields.u64", settings: {key: "sample", max_items: 2},
				inputs: {values: {type: "u64[2]", value: [1, 2]},
					occurrences: {type: "u64[1][2]", value: [[0], [1]]}}},
			{id: "packed", action: "tuple.pack2", inputs: {
				first: ref("batch", "fields"), second: {type: "bool", value: true}}},
			{id: "split", action: "tuple.unpack2", inputs: {tuple: ref("packed", "tuple")}},
		]}}));
	const port = await freeHttp();
	const service = spawn(path.resolve(runner), [...moduleOptions("vmf"), "serve", file, "--port", String(port)], {stdio: "ignore"});
	try {
		const url = `http://${host}:${port}`;
		await waitHttp(url, service);
		await page.goto(url);
		const click = name => page.getByRole("button", {name, exact: true}).click();
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const choose = (name, value) => config.getByLabel(name, {exact: true}).selectOption(value);
		const connect = (port, id, output) => choose(port + " binding", JSON.stringify(ref(id, output)));
		await expect(page.getByRole("button", {name: "Configure split", exact: true})).toContainText("first · field[2]");
		await click("Pack Tuple (2)");
		await connect("first", "input", "data");
		const options = config.getByLabel("second binding", {exact: true}).locator("option");
		await expect(options.filter({hasText: "input → data"})).toHaveCount(1);
		await expect(options.filter({hasText: "other → data"})).toHaveCount(0);
		await expect(options.filter({hasText: "child → value"})).toHaveCount(0);
		await click("Validate");
		await expect(page.getByRole("status")).toContainText("second");
		await choose("second binding", "literal");
		await choose("second literal type", "u64");
		await config.getByLabel("second literal", {exact: true}).fill("42");
		await click("Pack Tuple (3)");
		await connect("first", "pack2-1", "tuple");
		await choose("second binding", "literal");
		await choose("second literal type", "bool");
		await choose("third binding", "literal");
		await config.getByLabel("third literal type expression", {exact: true}).fill("optional<text>");
		await click("Apply third literal type expression");
		await expect(config.getByLabel("third literal", {exact: true})).toHaveValue(/"none"/);
		const shape = "tuple<tuple<octets,u64>,bool,optional<text>>";
		await expect(page.getByRole("button", {name: "Configure pack3-1"})).toContainText(shape);
		await click("Unpack Tuple (3)");
		await connect("tuple", "pack3-1", "tuple");
		await click("Unpack Tuple (2)");
		await connect("tuple", "unpack3-1", "first");
		await expect(page.getByRole("button", {name: "Configure unpack2-1"})).toContainText("second · u64");
		await click("Save flow");
		await expect(page.getByRole("status")).toHaveText("Flow saved");
		await page.reload();
		await expect(page.getByRole("button", {name: "Configure pack3-1"})).toContainText(shape);
		await run(runner, [...moduleOptions("vmf"), "run", file], {timeout: 7000});

		const invalid = JSON.parse(await fs.readFile(file, "utf8"));
		invalid.entry.nodes.find(node => node.id === "pack2-1").inputs.second = ref("other", "data");
		await page.locator("#file").setInputFiles({name: "invalid.json", mimeType: "application/json",
			buffer: Buffer.from(JSON.stringify(invalid))});
		await click("Configure pack2-1");
		await expect(config.getByLabel("second binding", {exact: true}).locator("option:checked"))
			.toContainText("Incompatible binding · other → data");
		await click("Validate");
		await expect(page.getByRole("status")).toContainText("unavailable");
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("wire VMF field cards on the board and reopen their mappings",
	async ({page}, testInfo) => {
		await page.setViewportSize({width: 1760, height: 1300});
		const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-vmf-board-"));
		const target = path.join(dir, "flow.json");
		const input = path.join(dir, "trigger.txt");
		const packetPath = path.join(dir, "demo.vmf");
		await fs.writeFile(input, "x");
		const literal = (type, value) => ({type, value});
		const constant = (id, label, type, value) => ({
			id, label, action: "core.constant", settings: {type},
			inputs: {value: literal(type, value)},
		});
		const source = {id: "read", action: "file.read", label: "Read demo trigger",
			settings: {path: input, max_bytes: 1}};
		const first = {id: "message", action: "vmf.message", label: "K01.1 library demo",
			settings: {message_number: "K01.1", message_standard: "MIL-STD-6017B",
				max_working_bytes: 65536, elements: [
					{key: "code", number_of_bits: 5},
					{key: "value", number_of_bits: 13},
				]}, subcards: []};
		const encoder = {id: "encoder", action: "vmf.encode-c",
			settings: {max_working_bytes: 2097152, max_encoded_bytes: 1024},
			inputs: {payload: ref("message", "payload")}};
		const sink = {id: "save", action: "file.write", label: "Write demo packet",
			settings: {path: packetPath}, inputs: {data: ref("encoder", "data")}};
		const project = nodes => ({format: "stream-pipeline/3", entry: {name: "main", nodes},
			records: {}, pipelines: {}});
		await fs.writeFile(target, JSON.stringify(project([
			source, constant("code-source", "Code · 3", "u64", 3),
			constant("value-source", "Value · 4660", "u64", 4660),
			first, encoder, sink,
		])));
		const port = await freeHttp();
		const service = spawn(path.resolve(runner), [...moduleOptions("vmf"), "serve", target, "--port", String(port)],
			{stdio: ["ignore", "ignore", "inherit"]});
		try {
			const url = `http://${host}:${port}`;
			await waitHttp(url, service);
			await page.goto(url);
			const config = page.getByRole("complementary", {name: "Card configuration"});
			const cluster = page.locator('.vmf-cluster[data-owner="message"]');
			const field = key => cluster.locator(`.vmf-subcard[data-vmf-key="${key}"]`);
			const selectField = key => field(key).getByRole("button",
				{name: "Configure field " + key, exact: true}).click();
			for (const key of ["code", "value"]) {
				await selectField(key);
				await config.getByRole("button", {name: "Add mapping", exact: true}).click();
				await config.getByLabel("value binding", {exact: true})
					.selectOption(JSON.stringify(ref(key + "-source", "value")));
				await expect(field(key).locator('[data-mapping][data-input="value"]'))
					.toHaveAttribute("title", key + "-source.value");
			}
			const save = page.getByRole("button", {name: "Save flow", exact: true});
			await save.click();
			await expect(page.getByRole("status")).toHaveText("Flow saved");
			const saved = JSON.parse(await fs.readFile(target, "utf8"));
			expect(saved.entry.nodes.find(node => node.id === "message").subcards
				.map(item => item.inputs.value)).toEqual([
				ref("code-source", "value"), ref("value-source", "value"),
			]);
			await page.reload();
			await expect(field("code").locator('[data-mapping][data-input="value"]'))
				.toHaveAttribute("title", "code-source.value");
			await expect(field("value").locator('[data-mapping][data-input="value"]'))
				.toHaveAttribute("title", "value-source.value");
			await expect(cluster.locator(".port.output")).toHaveCount(1);
			const shot = async name => {
				const hideLog = page.getByRole("button", {name: "Hide event log"});
				if (await hideLog.isVisible()) await hideLog.click();
				const image = testInfo.outputPath(name + ".png");
				await page.screenshot({path: image, fullPage: true});
				await testInfo.attach(name, {path: image, contentType: "image/png"});
			};
			await page.getByRole("button", {name: "Configure message", exact: true}).click();
			await shot("vmf-library-demo");
			await run(runner, [...moduleOptions("vmf"), "run", target], {timeout: 7000});
			const encoded = await fs.readFile(packetPath);
			expect(encoded.subarray(-3).toString("hex")).toBe("834602");

			await selectField("value");
			await config.getByLabel("Field key", {exact: true}).fill("renamed_value");
			const valueInput = key => field(key).locator('[data-mapping][data-input="value"]');
			await expect(valueInput("renamed_value")).toHaveAttribute("title", "value-source.value");
			await config.getByRole("button", {name: "Back to message"}).click();
			await config.getByRole("button", {name: "Move element up"}).click();
			await expect(cluster.locator(".vmf-subcard").first())
				.toHaveAttribute("data-vmf-key", "renamed_value");
			await expect(valueInput("renamed_value")).toHaveAttribute("title", "value-source.value");
			await config.getByRole("button", {name: "Remove element"}).first().click();
			const unresolved = cluster.locator(".vmf-orphans");
			await expect(unresolved).toBeVisible();
			await config.getByRole("button", {name: "Add field", exact: true}).click();
			await config.getByLabel("Field key", {exact: true}).last().fill("restored_value");
			await unresolved.getByRole("button", {name: /Configure unresolved mapping/}).click();
			await config.getByLabel("Target key", {exact: true}).selectOption("restored_value");
			await expect(valueInput("restored_value")).toHaveAttribute("title", "value-source.value");
			await expect(unresolved).toHaveCount(0);

			const mapping = (id, action, key, value, occurrence) => ({
				id, action, settings: occurrence === undefined ? {key} : {key, occurrence},
				inputs: {value: ref(value, "value")},
			});
			const nested = {...first, label: "Optional readings", settings: {
				...first.settings, elements: [{key: "details", optional: [
					{key: "samples", recurrence: {maximum: 4,
						body: {key: "reading", number_of_bits: 6}}},
				]}],
			}, subcards: [
				mapping("presence", "vmf.group-presence", "details", "presence-source"),
				mapping("count", "vmf.repeat-count", "samples", "count-source"),
				mapping("first", "vmf.field.u64", "reading", "first-source", [0]),
				mapping("second", "vmf.field.u64", "reading", "second-source", [1]),
			]};
			await fs.writeFile(target, JSON.stringify(project([
				source,
				constant("presence-source", "Include details · true", "bool", true),
				constant("count-source", "Readings · 2", "u64", 2),
				constant("first-source", "First reading · 7", "u64", 7),
				constant("second-source", "Second reading · 25", "u64", 25),
				nested, {...encoder, action: "vmf.encode-d"}, sink,
			])));
			await page.reload();
			await expect(field("details").locator('[data-vmf-key="samples"]')
				.locator('[data-vmf-key="reading"]')).toHaveCount(1);
			await expect(field("reading").locator('[data-mapping][data-input="value"]'))
				.toHaveCount(2);
			await selectField("reading");
			await shot("vmf-nested-fields");
			await page.getByRole("button", {name: "Validate", exact: true}).click();
			await expect(page.getByRole("status")).toHaveText("Valid flow");
		} finally {
			await stop(service);
			await fs.rm(dir, {recursive: true, force: true});
		}
	});

test("configure Lattice source field outputs as sub-cards", async ({page}) => {
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-lattice-board-"));
	const target = path.join(dir, "flow.json");
	await fs.writeFile(target, JSON.stringify({format: "stream-pipeline/3",
		entry: {name: "main", nodes: []}, records: {}, pipelines: {}}));
	const port = await freeHttp();
	const service = spawn(path.resolve(runner), [...moduleOptions("lattice_events"),
		"serve", target, "--port", String(port)],
		{cwd: dir, stdio: ["ignore", "ignore", "inherit"]});
	try {
		const url = `http://${host}:${port}`;
		await waitHttp(url, service);
		await page.goto(url);
		const palette = page.getByRole("complementary", {name: "Action palette"});
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const add = async label => {
			await palette.getByRole("button", {name: label, exact: true}).click();
			return config.locator(".config-heading + small").textContent();
		};
		const source = await add("Stream Lattice Entities");
		await config.getByRole("spinbutton", {name: "max_message_bytes", exact: true})
			.fill("65536");
		await config.getByRole("button", {name: "Add output", exact: true}).click();
		await config.getByLabel("Output name", {exact: true}).fill("name");
		await config.getByLabel("path", {exact: true}).fill("entity.aliases.name");
		const cluster = page.locator(`.lattice-cluster[data-owner="${source}"]`);
		await expect(cluster.locator('[data-lattice-output="name"] .port.output'))
			.toContainText("name · optional<text>");
		await config.getByRole("button", {name: "Back to Lattice", exact: true}).click();
		await expect(config.getByLabel("components", {exact: true})).toHaveCount(0);
		const fallback = await add("Optional Default");
		await config.getByLabel("value binding", {exact: true})
			.selectOption(JSON.stringify(ref(source, "name")));
		await config.getByLabel("fallback binding", {exact: true})
			.selectOption("literal");
		await config.getByLabel("fallback literal", {exact: true}).fill("unknown");
		await page.getByRole("button", {name: "Save flow", exact: true}).click();
		await expect(page.getByRole("status")).toHaveText("Flow saved");
		const saved = JSON.parse(await fs.readFile(target, "utf8"));
		const lattice = saved.entry.nodes.find(node => node.id === source);
		expect(lattice.subcards).toEqual([{id: "name", action: "lattice.get.text",
			settings: {path: "entity.aliases.name"}}]);
		expect(saved.entry.nodes.find(node => node.id === fallback).inputs.value)
			.toEqual(ref(source, "name"));
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("author and run a typed project with a recursive pipeline", async ({page}, testInfo) => {
	await page.setViewportSize({width: 1440, height: 1230});
	expect(runner, "STREAM_PIPELINE must name the executable").toBeTruthy();
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-project-"));
	const target = path.join(dir, "flow.json");
	const httpPort = await freeHttp();
	const service = spawn(path.resolve(runner), [...moduleOptions("xml", "tak", "vmf"), "serve", "--port", String(httpPort)],
		{cwd: dir, stdio: ["ignore", "ignore", "inherit"]});
	const sinkC = await udp();
	const sinkD = await udp();
	const sender = await udp();
	const sourcePort = await freeUdp();
	let headless;
	const browserErrors = [];
	page.on("pageerror", error => browserErrors.push(error.message));
	try {
		const url = `http://${host}:${httpPort}`;
		await waitHttp(url, service);
		const types = page.waitForResponse(response => response.url() === url + "/api/types");
		await page.goto(url);
		const metadata = await types;
		expect(metadata.ok()).toBeTruthy();
		expect(await metadata.json()).toEqual(expect.arrayContaining([
			{name: "json", literal: "json"},
			{name: "xml", literal: "text"},
			{name: "field", literal: "json"},
		]));
		const click = name => page.getByRole("button", {name, exact: true}).click();
		const palette = page.locator("#palette");
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const fill = (name, value) => page.getByLabel(name, {exact: true}).fill(String(value));
		const expectInlineSubmit = async (field, action, icon) => {
			const input = page.getByLabel(field, {exact: true});
			const submit = page.getByRole("button", {name: action, exact: true});
			await expect(submit).toHaveAttribute("title", action);
			await expect(submit).toHaveAttribute("type", "submit");
			await expect(submit).toHaveText(icon);
			const inputBox = await input.boundingBox();
			const buttonBox = await submit.boundingBox();
			expect(inputBox).not.toBeNull();
			expect(buttonBox).not.toBeNull();
			expect(buttonBox.x).toBeGreaterThanOrEqual(inputBox.x + inputBox.width);
			expect(buttonBox.y).toBeCloseTo(inputBox.y, 1);
			expect(buttonBox.height).toBeCloseTo(inputBox.height, 1);
		};
		const choose = (name, value) => config.getByLabel(name, {exact: true}).selectOption(value);
		const bind = (port, binding) => choose(port + " binding", JSON.stringify(binding));
		const variable = (port, name) => bind(port, {var: name});
		const connect = (port, from, output) => bind(port, ref(from, output));
		const add = async name => {
			await palette.getByRole("button", {name, exact: true}).click();
			return config.locator(".config-heading + small").textContent();
		};
		const notice = page.getByRole("status");
		const shot = async name => {
			const image = testInfo.outputPath(name + ".png");
			await page.screenshot({path: image, fullPage: true});
			await testInfo.attach(name, {path: image, contentType: "image/png"});
		};

		await expect(page.getByRole("heading", {name: "Entry · main"})).toBeVisible();
		await expect(fs.stat(target)).rejects.toMatchObject({code: "ENOENT"});
		const source = await add("Receive UDP");
		await fill("Card name", "Receive synthetic CoT");
		await fill("address", host);
		await fill("port", sourcePort);
		await click("Edit entry name");
		await expectInlineSubmit("Entry name", "Apply name", "✓");
		await fill("Entry name", "demo");
		await click("Apply name");
		await expect(page.getByRole("heading", {name: "Entry · demo"})).toBeVisible();
		await expect(page.getByRole("button", {name: "Configure " + source})).toContainText("Receive synthetic CoT");
		await click("Event queue");
		await expect(config.getByLabel("Event queue capacity")).toHaveValue("1");
		await fill("Event queue capacity", 0);
		await expect(config.getByLabel("Event queue capacity")).toHaveAttribute("aria-invalid", "true");
		await fill("Event queue capacity", 4);

		await fill("New record name", "sample");
		await expectInlineSubmit("New record name", "Add record", "+");
		await page.getByLabel("New record name", {exact: true}).press("Enter");
		await fill("New field name", "code");
		await click("Add record field");
		await fill("New field name", "note");
		await click("Add record field");
		await choose("note type", "text");
		await choose("note presence", "optional");

		await fill("New pipeline name", "last");
		await click("Add pipeline");
		await fill("New parameter name", "items");
		await click("Add parameter");
		await fill("items type expression", "u64[N]");
		await click("Apply items type expression");
		await fill("New parameter name", "current");
		await click("Add parameter");
		await choose("Decreasing parameter", "items");
		await click("Clause 1");
		await choose("items pattern", "empty");
		await variable("Return", "current");
		await click("Add clause");
		await choose("items pattern", "cons");
		await fill("items head name", "first");
		await fill("items tail name", "rest");
		await choose("Clause result", "tailcall");
		await variable("items", "rest");
		await variable("current", "first");
		await expect(palette.getByRole("button", {name: "Receive UDP", exact: true})).toHaveCount(0);
		await shot("02-recursive-pipeline");

		await fill("New pipeline name", "extract");
		await click("Add pipeline");
		await fill("New parameter name", "xml");
		await click("Add parameter");
		await choose("xml type", "xml");
		await choose("Result type", "record<sample>");
		await click("Clause 1");
		const xpath = await add("Select XPath");
		await fill("Card name", "Extract code");
		await fill("expression", "/event/detail/sample/@code");
		await variable("xml", "xml");
		await shot("01-xpath-extraction");
		const resolved = await add("Optional Default");
		await connect("value", xpath, "text");
		await choose("fallback binding", "literal");
		await config.getByLabel("fallback literal", {exact: true}).fill("0");
		const cast = await add("Checked cast");
		await choose("type", "u64");
		await connect("value", resolved, "value");
		const record = await add("Make Record");
		await connect("code", cast, "value");
		await click("Clause 1");
		await connect("Return", record, "value");

		await click("Entry demo");
		const constant = await add("Constant");
		await choose("type", "field");
		await choose("value binding", "literal");
		const assignment = {key: "code", occurrence: [], type: "u64", value: 17};
		const fieldLiteral = config.getByLabel("value literal", {exact: true});
		await expect(fieldLiteral).toHaveJSProperty("tagName", "TEXTAREA");
		await fieldLiteral.fill(JSON.stringify(assignment));
		const cot = await add("Normalize TAK datagram");
		await connect("data", source, "data");
		const valid = await add("Validate CoT");
		await connect("xml", cot, "xml");
		const extracted = await add("Call extract");
		await connect("xml", valid, "xml");
		const code = await add("Select Field");
		await choose("field", "code");
		await connect("record", extracted, "value");
		const array = await add("Build array");
		await choose("type", "u64");
		await click("Add item input");
		await fill("item.0 literal", 8);
		await click("Add item input");
		await connect("item.1", code, "value");
		await expect(page.getByRole("button", {name: "Configure " + array})).toContainText("u64[2]");
		const last = await add("Call last");
		await connect("items", array, "array");
		await choose("current binding", "literal");
		await fill("current literal", 0);
		const field = await add("Unsigned Integer Field");
		await fill("key", "code");
		await connect("value", last, "value");
		const join = await add("Build array");
		await config.getByLabel("type expression", {exact: true}).fill("optional<field>");
		await config.getByRole("button", {name: "Apply type expression"}).click();
		await click("Add item input");
		await connect("item.0", field, "field");
		const layout = await add("VMF Layout");
		await fill("message_number", "K01.1");
		await click("Add field");
		await fill("Field key", "code");
		await fill("Width in bits", 6);
		await shot("03-vmf-layout");

		const payload = await add("Assemble VMF payload");
		await fill("max_working_bytes", 65536);
		await connect("layout", layout, "layout");
		await connect("fields", join, "array");
		const encoders = {};
		for (const [revision, socket] of [["C", sinkC], ["D", sinkD]]) {
			const encoded = encoders[revision] = await add("Encode VMF " + revision);
			for (const [key, value] of Object.entries({max_encoded_bytes: 1024, max_working_bytes: 2097152})) await fill(key, value);
			await connect("layout", layout, "layout");
			await connect("payload", payload, "payload");
			await add("Send UDP");
			await fill("Card name", "Send VMF " + revision);
			await fill("address", host);
			await fill("port", socket.address().port);
			await connect("data", encoded, "data");
		}

		await click("Validate");
		await expect(notice).toHaveText("Valid flow");
		await click("Save flow");
		await expect(notice).toHaveText("Flow saved");
		const savedText = await fs.readFile(target, "utf8");
		const saved = JSON.parse(savedText);
		expect(saved.format).toBe("stream-pipeline/3");
		expect(saved.event_queue_capacity).toBe(4);
		expect(saved.entry.name).toBe("demo");
		expect(saved.records.sample).toEqual({code: {type: "u64"}, note: {type: "text", optional: true}});
		expect(saved.pipelines.last).toMatchObject({
			decreases: "items",
			inputs: {items: {type: "u64[N]"}},
			clauses: [
				{patterns: {items: {tag: "empty"}}, return: {var: "current"}},
				{patterns: {items: {tag: "cons", head: "first", tail: "rest"}},
					tailcall: {pipeline: "last", inputs: {items: {var: "rest"}, current: {var: "first"}}}},
			],
		});
		expect(saved.entry.nodes.find(card => card.id === constant).inputs.value).toEqual({
			type: "field", value: assignment,
		});
		expect(saved.entry.nodes.find(card => card.id === last)).toEqual({
			id: last, call: "last", inputs: {items: ref(array, "array"), current: {type: "u64", value: 0}},
		});
		const download = page.waitForEvent("download");
		await click("Export JSON");
		const exported = path.join(dir, "exported.json");
		await (await download).saveAs(exported);
		expect(await fs.readFile(exported, "utf8")).toEqual(savedText);
		await page.reload();
		await expect(page.getByRole("button", {name: "Pipeline last", exact: true})).toBeVisible();
		await click("Event queue");
		await expect(config.getByLabel("Event queue capacity")).toHaveValue("4");
		await page.locator("#file").setInputFiles(exported);
		await expect(notice).toContainText("Imported flow");
		await click("Pipeline last");
		await click("Clause 2");
		await expect(config.getByLabel("items binding")).toHaveValue(JSON.stringify({var: "rest"}));
		await click("Entry demo");
		await click("Save flow");
		await expect(notice).toHaveText("Flow saved");
		await click("Start saved flow");
		await expect(page.locator("#state")).toHaveText("Running");
		const xml = await fs.readFile(path.join(root, "examples/synthetic.xml"));
		const guiDatagrams = Promise.all([packet(sinkC), packet(sinkD)]);
		await send(sender, xml, sourcePort);
		const gui = await guiDatagrams;
		const outcome = page.locator("#outcomes").getByRole("row").filter({hasText: last}).first();
		await expect(outcome).toBeVisible();
		await expect(outcome).toContainText("ok");
		const nested = page.getByRole("cell", {name: /Extract code.*extract.*clause 1/});
		await expect(nested).toBeAttached();
		const encodeC = page.getByRole("button", {name: "Configure " + encoders.C, exact: true});
		await encodeC.click();
		await page.locator("#board").evaluate(board => board.scrollLeft = board.scrollWidth);
		await shot("04-running-cot-to-vmf");
		await click("Stop flow");
		await expect(page.locator("#state")).toHaveText("Stopped");

		headless = spawn(runner, [...moduleOptions("xml", "tak", "vmf"), "run", target, "--events", "1"],
			{stdio: "ignore"});
		const exited = once(headless, "exit");
		await waitUdp(sourcePort);
		const datagrams = Promise.all([packet(sinkC), packet(sinkD)]);
		await send(sender, xml, sourcePort);
		const packets = await datagrams;
		expect(await exited).toEqual([0, null]);
		expect(packets).toEqual(gui);
		for (const [index, revision] of ["C", "D"].entries()) {
			const authoredLayout = saved.entry.nodes.find(card => card.id === layout);
			const decoded = await decode(dir, authoredLayout, revision, packets[index]);
			expect(decoded.identity).toEqual({area: 1, number: 1, umf: 2, version: index ? 7 : 8});
			expect(decoded.fields).toEqual([{key: "code", occurrence: [], type: "u64", value: 17}]);
		}
		expect(browserErrors).toEqual([]);
	} finally {
		if (headless) await stop(headless);
		await stop(service);
		sender.close();
		sinkC.close();
		sinkD.close();
		await fs.rm(dir, {recursive: true, force: true});
	}
});

test("resolve Optional transformations and array item tuples after reload", async ({page}) => {
	const dir = await fs.mkdtemp(path.join(os.tmpdir(), "stream-optional-map-"));
	const file = path.join(dir, "flow.json");
	const pair = "tuple<octets,optional<u64>>";
	const maybe = "optional<u64>";
	const unary = (type, result, binding) => ({inputs: {x: {type}}, result: {type: result},
		clauses: [{nodes: [], return: binding}]});
	await fs.writeFile(file, JSON.stringify({format: "stream-pipeline/3", records: {},
		pipelines: {
			read: unary(pair, maybe, {type: maybe, value: {none: true}}),
			keep: unary(maybe, maybe, {var: "x"}),
			number: unary("u64", "u64", {var: "x"}),
		}, entry: {name: "main", nodes: [
			{id: "source", action: "file.read", settings: {path: file, max_bytes: 8192}},
			{id: "rows", action: "array.make", settings: {type: "octets"},
				inputs: {"item.0": ref("source", "data")}},
		]}}));
	const port = await freeHttp();
	const service = spawn(path.resolve(runner), ["serve", file, "--port", String(port)], {stdio: "ignore"});
	try {
		const url = `http://${host}:${port}`;
		await waitHttp(url, service);
		await page.goto(url);
		const click = name => page.getByRole("button", {name, exact: true}).click();
		const config = page.getByRole("complementary", {name: "Card configuration"});
		const select = name => config.getByLabel(name, {exact: true});
		const connect = (port, id, output = "value") =>
			select(port + " binding").selectOption(JSON.stringify(ref(id, output)));
		const tile = id => page.getByRole("button", {name: "Configure " + id, exact: true});

		await click("None");
		await select("type").selectOption("u64");
		await click("Pack Tuple (2)");
		await connect("first", "source", "data");
		await connect("second", "none-1");
		await click("Some");
		await connect("value", "pack2-1", "tuple");
		await click("Optional Map");
		await connect("value", "some-1");
		await expect(select("pipeline").locator("option[value=number]")).toHaveCount(0);
		await select("pipeline").selectOption("read");
		await expect(tile("map-1")).toContainText("Optional Map · read");
		await expect(tile("map-1")).toContainText("value · optional<optional<u64>>");
		await click("Optional Flat Map");
		await connect("value", "map-1");
		await expect(select("pipeline").locator("option[value=number]")).toHaveCount(0);
		await select("pipeline").selectOption("keep");
		await click("Is Present");
		await connect("value", "flat-map-1");
		await click("Each Array Item");
		await connect("array", "rows", "array");
		await expect(tile("each-1")).toContainText("value · tuple<u64,octets>");
		await click("Save flow");
		await expect(page.getByRole("status")).toHaveText("Flow saved");
		await page.reload();
		await expect(tile("map-1")).toContainText("value · optional<optional<u64>>");
		await tile("flat-map-1").click();
		await expect(select("pipeline")).toHaveValue("keep");
		await expect(select("value binding")).toHaveValue(JSON.stringify(ref("map-1", "value")));
		await expect(tile("flat-map-1")).toContainText("value · optional<u64>");
		await expect(tile("each-1")).toContainText("value · tuple<u64,octets>");
		await run(runner, ["run", file], {timeout: 7000});
		await click("Pipeline keep");
		await click("Clause 1");
		await click("Optional Map");
		await expect(select("pipeline").locator("option[value=keep]")).toHaveCount(0);
	} finally {
		await stop(service);
		await fs.rm(dir, {recursive: true, force: true});
	}
});
