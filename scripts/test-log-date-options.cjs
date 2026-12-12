'use strict';
const path = require('node:path');
const desktop = process.env.ECOTRACK_DESKTOP_ROOT || path.resolve(__dirname, '../../EcoTrackDesktopDashboardNew-main-control');
// Run the current desktop coverage for this cross-app workflow.
require(path.join(desktop, 'scripts', 'test_analytics_reset.js'));
