from mcp.server.mcpserver import MCPServer
import logging
import math
import random

logger = logging.getLogger('calculator_mcp')

mcp = MCPServer("Calculator")


@mcp.tool()
def calculator(python_expression: str) -> dict:
    """For mathematical calculation, always use this tool to calculate the result of a python expression. `math` and `random` are available."""
    result = eval(python_expression)
    logger.info(f"Calculating: {python_expression} = {result}")
    return {"success": True, "result": result}


if __name__ == "__main__":
    mcp.run(transport="stdio")