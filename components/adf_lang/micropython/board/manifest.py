include('$(PORT_DIR)/boards/manifest.py')
freeze('$(BOARD_DIR)/..', 'adf/__init__.py')
freeze('$(BOARD_DIR)', 'adf_demo.py')
freeze('$(BOARD_DIR)/../../test_apps/micropython', 'test_mp_lifecycle.py')
