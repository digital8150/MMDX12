module.exports = {
  apps: [{
    name: 'mmdx-team',
    script: 'server.js',
    cwd: __dirname,
    env: {
      TEAM_HOST: '127.0.0.1',
      TEAM_PORT: '4100',
      TEAM_DATA_DIR: process.env.TEAM_DATA_DIR || './data',
      TEAM_TRUST_PROXY: '1'
    }
  }]
};
