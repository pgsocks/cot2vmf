const { defineConfig } = require("@playwright/test");

module.exports = defineConfig({
	testDir: ".",
	timeout: 45000,
	expect: {timeout: 6000},
	workers: 1,
	use: {
		browserName: "chromium",
		actionTimeout: 7000,
		viewport: {width: 1440, height: 1000},
		trace: "retain-on-failure",
	},
	reporter: "list",
});
